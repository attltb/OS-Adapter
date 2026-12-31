/*
 * present.c — host-side display presenter.
 *
 * Takes guest_surface + hypervisor_surface, composes them according to
 * the active UI layer, and blits the result to the GOP framebuffer.
 * Runs on the HOST timer clock so the screen keeps updating even while
 * the guest is paused.
 */

#include "render/guest_view.h"
#include <stdlib.h>              /* getenv / atoi — §present-log-every */
#include "render/present.h"
#include "render/fb.h"
#include "render/render_ctx.h"
#include "render/logscreen.h"
#include "host/seat.h"
#include "ui/ui_switcher.h"
#include "render/postfx.h"
#include "render/gl_postfx.h"
#include "render/compositor.h"
#include "render/surface.h"
#include "render/disp_t.h"
#include "ui/ui.h"
#include "ui/ui_boot.h"
#include "ui/ui_modal.h"
#include "ui/ui_mscreen.h"
#include "ui/ui_toast.h"
#include "tools/timer.h"
#include "tools/tsc.h"
#include "tools/serial.h"
#include "tools/debug/config.h"
#include "render/ext_scanout.h"     /* §v3d — the guest GPU's scanout as a dma-buf */
#include "host/gl_dmabuf.h"
#include <unistd.h>                 /* close */

/* 60 Hz — the usual host monitor rate.  ★No longer an interval: the only thing
 * it still feeds is the frame-budget threshold the [present] log gates on.  The
 * grid it used to pace was retired by §vsync-paced (667c9107), and the retune
 * this comment used to describe (present_set_vtotal) is a permanent no-op — see
 * the §contract at the bottom of this file.
 * Rhythm ownership: docs/platform/DESIGN-LINUX-KVM-PIVOT.md §5.4.1. */
#define PRESENT_INTERVAL_DEFAULT_US  16667ULL
/* §vsync-paced: the timer only POKES the presenter — it is not the pacer.
 *
 * The submit never waits: SDL runs with vsync off (SetSwapInterval(0), no
 * PRESENTVSYNC) and DRM's page-flip is deliberately non-blocking (drm.c
 * flip_in_flight).  The rhythm is consumer-driven (DESIGN-LINUX-KVM-PIVOT.md
 * §5.4.1): each poke asks the backend's sink — DRM answers READY / BUSY from its
 * page-flip completion, and an axis with no signal (UNKNOWN: SDL window) gets
 * its slots from the host-display-period time floor below.  The poke rate is
 * only the granularity at which a slot is noticed. */
#define PRESENT_POKE_US               1000ULL
/* §5.4.1 시간 바닥 — 소비자 신호가 없는 축에서 vblank 를 대신한다.
 *
 * ★값은 여기 없다.  주기는 디스플레이에 묻고(fb_display_period_us) 아래 셋은 그
 * «대답이 없거나 쓰레기일 때» 의 방어벽일 뿐이다.  60 Hz 를 상수로 박아 두면
 * 144 Hz 패널에서 조용히 저더가 생기고, 그게 하드코딩이 나쁜 이유의 전부다.
 *
 * (여기 있던 PRESENT_PACED_MIN_US / PRESENT_INTERVAL_MIN|MAX_US 는 지웠다: 앞의
 *  둘은 「게스트 CRTC 가 호스트 주기를 정한다」는 죽은 모델의 잔재였고, 3 ms 는
 *  디스플레이 주기가 아니라 「백엔드가 기다렸나」를 가르던 다른 질문의 답이었다.) */
#define PRESENT_PERIOD_FALLBACK_US   16667ULL  /* 조회 실패 = 60 Hz, 여기 한 곳에서만 */
#define PRESENT_PERIOD_MIN_US         4000ULL  /* 250 Hz — 쓰레기 EDID 방어 */
#define PRESENT_PERIOD_MAX_US        33333ULL  /* 30 Hz */

static UINT64 PRESENT_INTERVAL_US = PRESENT_INTERVAL_DEFAULT_US;

/* §present-log-coalesce (아래 그 주석 참조) — 예산 초과 줄을 몇 개까지 그대로
 * 내보내고, 그 뒤로는 몇 ms 마다 한 줄로 묶을지. */
#define PRESENT_LOG_VERBATIM     3
#define PRESENT_LOG_SUMMARY_MS   5000

/* §min-interval — REMOVED (was: never submit faster than the guest produces).
 *
 * It was declared, never read, and §5.4.1 reversed its direction anyway: capping
 * the host at "the rate the guest produces" is itself producer-driven.  Under
 * consumer-driven rhythm the guest's rate is not a ceiling on the presenter, it
 * is irrelevant to it — the host draws when its display can take a frame and
 * takes whichever guest frame is newest then.  What replaced it is the time
 * floor below, whose period comes from the HOST display. */

/* §5.4.1 backend seam — weak defaults describe an axis with no consumer signal
 * (SDL window, bare-metal GOP).  host/drm.c overrides both. */
__attribute__((weak)) present_sink_t fb_present_sink_state(void) { return PRESENT_SINK_UNKNOWN; }
__attribute__((weak)) UINT64 fb_display_period_us(void) { return 0; }
__attribute__((weak)) BOOLEAN fb_present_slot_open(void) { return TRUE; }
__attribute__((weak)) void fb_present_compose_begin(void) { }

/* 신호 없는 축의 대체 격자 주기(µs).  PRESENT_PERIOD=<us> 로 강제 (0 = 격자
 * 없음 = 콘텐츠 도착 즉시 그리는 종전 동작, A/B 대조군). */
static UINT64 present_period_us(void)
{
    static int   knob_read;
    static INT64 knob_us;                      /* <0 = 미설정 */
    if (!knob_read) {
        const char *e = getenv("PRESENT_PERIOD");
        knob_us = (e && *e) ? (INT64)atoi(e) : -1;
        knob_read = 1;
    }
    if (knob_us >= 0) return (UINT64)knob_us;

    UINT64 p = fb_display_period_us();          /* 백엔드마다 캐시 정책이 다르다 */
    if (!p) p = PRESENT_PERIOD_FALLBACK_US;
    if (p < PRESENT_PERIOD_MIN_US) p = PRESENT_PERIOD_MIN_US;
    if (p > PRESENT_PERIOD_MAX_US) p = PRESENT_PERIOD_MAX_US;
    return p;
}

/* §5.4.1 — 「지금이 그릴 슬롯인가」.  슬롯이면 소비하고 다음 슬롯으로 전진한다.
 *
 * ★rate-limit 이 아니라 격자다.  이 자리에 처음 넣었던 것은 「마지막 그리기로부터
 * period 만큼 지났나」를 묻는 rate-limit 이었는데, 그러면 **기준점이 생산자를 따라
 * 다닌다**: 게스트가 27 ms 주기로 내면 그리기도 27 ms 주기가 되고 draw_dt 에 27000 이
 * 찍힌다.  그건 소비자 주도가 아니다.  기준점이 호스트 시계여야 draw_dt 가 주기의
 * «배수» 로만 나온다 — 게스트가 늦은 슬롯은 그냥 비고 다음 배수로 넘어간다.
 *
 * 667c9107 이 없앤 격자와 헷갈리지 말 것.  그 격자의 죄는 격자라는 게 아니라
 * **블로킹 제출과 경쟁하는 두 번째 독립 시계**였다는 것이다.  이 격자는 신호가
 * 아예 없는 축에서만 돌고(READY 축은 이벤트가 틱이다 — 둘은 배타다), 경쟁할 상대가
 * 없다.
 *
 * 빚은 안 쌓는다: 한 주기 이상 밀리면(무거운 프레임, 유휴 복귀) 지나간 슬롯을 몰아서
 * 그리지 않고 지금을 기준으로 다시 잡는다. */
static UINT64 g_next_slot_tsc;

static BOOLEAN present_grid_due(UINT64 now_tsc)
{
    UINT64 period_us = present_period_us();
    if (!period_us) return TRUE;                       /* 격자 없음 */
    UINT64 step = period_us * tsc_per_us;
    if (!step) return TRUE;
    if (!g_next_slot_tsc) {                            /* 첫 슬롯은 즉시 */
        g_next_slot_tsc = now_tsc + step;
        return TRUE;
    }
    if ((INT64)(now_tsc - g_next_slot_tsc) < 0) return FALSE;
    g_next_slot_tsc += step;
    if ((INT64)(now_tsc - g_next_slot_tsc) >= 0)       /* 한 주기 이상 밀렸다 */
        g_next_slot_tsc = now_tsc + step;
    return TRUE;
}

/* §slot-grace (2026-12-20 user) — an empty slot stays open a little: 3 ms, at most a quarter of the period.
 *
 * Host grid 60.00 Hz · guest display 59.94 Hz: every ~16 s the publish meets the slot, and there the ±1 ms of the poke
 * decided it anew each time — «nothing yet», pass, two frames at the next slot, one of them dropped — 12-17 times in half
 * a second.  With the grace such a frame goes out 1-3 ms late instead; what is left is the one empty slot per beat that two
 * different rates must have.  The grid itself does not move (the next slot is still its multiple), so the guest does not
 * become the pacer.  Signal-less axis only: DRM's slot is the flip event.  PRESENT_GRACE_US=<us> · 0 = pass at once. */
#define PRESENT_GRACE_US  3000ULL
static UINT64 g_slot_open_tsc;             /* the open slot's start · 0 = none */

static BOOLEAN present_slot_expired(UINT64 now_tsc, UINT64 period_us)
{
    static INT64 grace = -1;
    if (grace < 0) {
        const char *e = getenv("PRESENT_GRACE_US");
        grace = (e && *e && atoi(e) >= 0) ? (INT64)atoi(e) : (INT64)PRESENT_GRACE_US;
    }
    UINT64 g = (UINT64)grace;
    if (g > period_us / 4) g = period_us / 4;
    return tsc_to_us(now_tsc - g_slot_open_tsc) >= g;
}

static int    g_present_handle    = -1;

static volatile int presenting;          /* re-entrancy guard — safety, not pacing */

/* Pacing: ★RETIRED FROM THIS FILE — there is no pacer here any more.
 *
 * What stood here was an absolute grid (next_tsc += interval per fire, never
 * re-based on when the callback ran).  §vsync-paced removed it (667c9107)
 * because a submit that blocked on vsync pushed the next slot past its deadline
 * and the two pacers fought: measured submit interval swung 16.7 -> 34.7 ms.
 * The storage went with it — do not reintroduce a due-time here.
 *
 * The lesson worth keeping is why the grid had replaced something worse: an
 * accounting that counted MISSED FIRINGS (pending_skip / skip_credit / forced /
 * reent).  How many firings a consumer sees depends on the dispatch backend —
 * one that re-enters the callback delivers them and the re-entrancy guard counts
 * them, while this one collapses them into a single pending flag and they vanish
 * (every hardware log shows reent=0).  Time does not depend on the backend;
 * firing counts do.
 *
 * Where the rhythm is SUPPOSED to come from now: the consumer (host display),
 * per docs/platform/DESIGN-LINUX-KVM-PIVOT.md §5.4.1.  Not from this timer, and not from
 * the guest. */
/* §vsync-paced: when the last submit returned = when the display took a frame. */
static UINT64 g_last_submit_tsc;
/* §min-interval: publish seq of the frame we last put on the display. */
static UINT32 g_last_submitted_seq;
/* §post-overlay — fold of the post-compositor state as of the last frame we
 * actually put on the display. */
static UINT64 g_last_overlay_token;

/* ---- Present trace ------------------------------------------------
 * "화면은 유지되는데 게스트 프레임을 건너뛴다" 를 진단하기 위한 계측.
 *
 * 그 증상은 present_frame 이 안 도는 것이지 화면이 죽은 게 아니다.  여기서
 * 도는 경로는 둘뿐이라 원인도 둘로 좁혀진다:
 *   (1) 한 프레임이 오래 걸리면 그동안 들어온 poke 가 재진입 가드에 막혀 통째로
 *       버려진다 (sk_reent).  promote 직후 첫 프레임은 버퍼 교체로 전체 재도색이고
 *       GL 이면 셰이더 컴파일까지 겹쳐 느리다.
 *   (2) fb_flush 안의 drain_flip — page-flip 이벤트가 안 오면 poll 이 100 ms 씩
 *       먹는다.  그 시간이 다시 dur_us 로 들어가 (1) 을 키우는 되먹임까지 있다.
 * 그래서 compose 와 flush 를 나눠 재고, skip 을 세고, 둘을 한 줄에 같이 낸다.
 *
 * ★이상한 프레임에서만 찍는다 — 예산 초과 또는 sk_reent (「missed >= 2」 게이트는
 * b6da45d7 에서 없앴다: 그 값은 유휴였지 손실이 아니었다).  비교 기준이 필요하면
 * PRESENT_LOG=<n> 으로 정상 프레임도 n 장마다 찍는다.  디스플레이 전환 직후 90
 * 프레임을 무조건 찍는 창이 있었는데, 정상 프레임까지 수십 줄이 연달아 나와
 * "뭔가 폭주한다" 로 읽혔다.  진단 대상이 아니라 진단 도구가 만든 혼란이다.
 * 조용히 있다가 이상할 때만 말하는 쪽이 맞다. */
/* Storage for the fb backend's flush breakdown (declared in fb.h).  Here rather
 * than in a backend because every backend feeds the same trace below. */
UINT64 fb_flush_drain_us, fb_flush_copy_us, fb_flush_submit_us;
UINT64 fb_flush_since_vbl_us, fb_flush_vbl_gap;   /* §submit-phase — fb.h 참조 */
UINT64 fb_flush_copy_bytes;     /* §copy-bytes — 백엔드가 채운다 (fb.h) */
/* §frame-split — `dur − flush` 가 통짜였다.  실측(SDL, 1440x1080)에서 그 잔여가
 * 9.3 ms 로 업로드(6 ms)보다 **컸는데** 어디서 쓰는지 이름이 없었다.  합성과 후처리
 * (확대·AA·CRT)를 갈라 재면 프레임 예산 전체가 이름을 갖는다. */
static UINT64 g_compose_us, g_postfx_us;

/* Call cadence vs draw cadence.
 *
 * dur says how long a draw took; neither says how often we were CALLED or how
 * often we actually DREW, and those are the numbers that decide whether a stall
 * costs frames.  The worker collapses firings that arrive while it is busy, so
 * the call cadence is not simply the registered interval and cannot be assumed.
 *
 * tick_dt — entry to entry, i.e. how often the backend actually reached us
 * draw_dt — draw to draw, i.e. the effective present rate */
static UINT64 g_last_tick_tsc, g_last_draw_tsc;

static UINT64 g_last_flush_us;
static UINT64 g_present_seq;
/* §5.4.1 — 이 프레임이 어느 리듬으로 나왔나.  구성마다 답이 다르고(DRM=이벤트,
 * SDL=바닥) 로그 한 줄만 보고는 구별이 안 되므로 같이 싣는다. */
static present_sink_t g_last_sink;
static UINT64 g_last_period_us;    /* 격자 주기 (0 = 이벤트가 틱인 축) */
/* 재진입으로 떨어진 fire 수 — 페이싱이 아니라 구성 진단용.
 *
 * 이 백엔드는 워커가 바쁘면 pending 플래그 하나로 합쳐버려서 콜백을 재호출하지
 * 않는다.  그래서 reent 는 항상 0 이고, 0 이 아니면 디스패치 구성이 다르다는
 * 신호다 (재진입하는 백엔드 = AP 직접 호출).  ★격자가 사라진 지금은 이 값이 그냥
 * 「그릴 수 있었는데 못 그린 poke 수」다 — 아래 로그가 그래서 이걸 트리거로 쓴다. */
static volatile UINT32 g_skips_reent;

/* Display-backend bring-up seam.  Bare metal sets up the GOP framebuffer once in
 * host_init, so this is a no-op there (weak default).  The Linux/KVM backends
 * (host_sdl_fb / host_drm) override it with a strong definition: the SDL/DRM
 * surface must be created lazily on THIS thread — present_tick runs on the
 * dedicated present worker, the one thread allowed to own the window/KMS master
 * — before the first present_frame, whose `fb.initialized` gate would otherwise
 * never lift.  Idempotent: returns immediately once the surface exists. */
__attribute__((weak)) void host_display_ensure(void) {}

/* Phase-1 boot splash hooks (host_drm overrides; SDL / bare-metal = no-op).
 * While efifb is up but the GPU DRM isn't promoted yet, present_tick draws the
 * animated splash straight to efifb instead of the POST composite. */
__attribute__((weak)) int  host_display_in_splash(void) { return 0; }
__attribute__((weak)) void host_display_splash_tick(void) {}
__attribute__((weak)) int  host_display_settled(void) { return 1; }   /* bare metal: no pump needed */
__attribute__((weak)) int  host_display_promoted(void) { return 1; }  /* no promotion phase */

/* GPU postfx 를 쓰는 백엔드는 present_frame 이 도는 스레드에 그래픽
 * 컨텍스트를 붙여야 한다.  present_frame 은 국면에 따라 주인이 바뀌기
 * 때문이다 — POST 동안은 메인 스레드 (g_worker_suspended, present_now),
 * 그 뒤로는 present 워커.  EGL/GL 컨텍스트는 한 번에 한 스레드에서만
 * current 라서, 한쪽에 묶어두면 다른 국면의 프레임이 통째로 버려진다
 * (실기: POST 화면이 갱신되지 않고 eglSwapBuffers 가 EGL_BAD_SURFACE 로
 * 반복 실패).  CPU 경로 백엔드에서는 no-op. */
/* Backends without a window (DRM/bare metal) have nothing to pump. */
__attribute__((weak)) void fb_pump_events(void) {}
/* §win-follow — a desktop window that changes size (dragged · Follow Guest · full screen): the backend bumps this
 * when fb.width/height changed, and the gate draws once more even with nothing new from the guest; the guest's
 * picture size goes the other way, for a window that follows it. */
__attribute__((weak)) UINT32 fb_geom_gen(void) { return 0; }
__attribute__((weak)) void fb_guest_size(UINT32 w, UINT32 h) { (void)w; (void)h; }
static UINT32 g_last_geom_gen;

__attribute__((weak)) void host_display_gl_bind(void) {}
__attribute__((weak)) void host_display_head2_tick(void) {}
__attribute__((weak)) void host_display_gl_unbind(void) {}


/* During the pre-run-loop POST phase the main thread owns rendering (synchronous
 * present_now); the present worker must stay out so its present_frame — which
 * resets hypervisor_surface.dirty — can't race the main thread's POST draws and
 * drop a frame's dirty marks (the chrome header lines + logos went missing
 * intermittently).  pause sets the gate and DRAINS any in-flight worker present;
 * resume clears it before the guest run loop / Setup loop pumps the worker. */
static volatile int g_worker_suspended;
void present_pause_worker(void)
{
    g_worker_suspended = 1;
    /* ★이 드레인은 «바쁜 대기» 다.  인플라이트 present 한 장이 오래 걸리면
     * POST 는 여기서 통째로 선다 — 그것도 메모리 카운트업 «직전» 이라
     * 화면은 0K 에서 얼어붙는다.  안 재면 그 정지는 원인 없는 정지로 보인다. */
    UINT64 t0 = tsc_rdtsc();
    while (presenting) __asm__ volatile("pause");
    UINT64 spin = tsc_to_us(tsc_rdtsc() - t0);
    if (spin > 1000)
        serial_printf("[present] pause_worker drained %d us (screen held there)\n",
                      (UINT64)spin);
}
void present_resume_worker(void) { g_worker_suspended = 0; }

/* do_flush=FALSE 는 "백버퍼까지만 채우고 화면에는 내보내지 않는다".
 *
 * 디스플레이 백엔드가 스캔아웃 대상을 갈아끼울 때 쓴다: 새 버퍼로 modeset 을
 * 건 다음에 칠하면 그 사이 한 프레임이 무조건 빈 채로 화면에 나간다 (검정
 * 깜빡임).  대상을 fb.* 에 먼저 공표하고 여기서 한 프레임 칠한 뒤, 칠해진
 * 버퍼로 modeset 하면 새 스캔아웃의 첫 픽셀이 이미 올바른 내용이라 전환이
 * 관측되지 않는다.  flip/flush 는 호출자 (modeset) 가 책임진다. */

/* §post-overlay — the post-compositor elements, as ONE table with TWO readers.
 *
 * `fn` draws; `state` reports, cheaply, everything that would change what `fn`
 * draws.  The second column exists because the presenter's gate
 * (present_have_new) runs BEFORE any of these are drawn, and it used to ask only
 * two questions: is there a newer guest frame, and is the Layer-1 menu canvas
 * dirty.  While the host UI is up the guest is frozen and publishes nothing, so
 * the menu canvas was the only way through — and every element below changes
 * without touching it.
 *
 * The cost was not cosmetic.  Moving the mouse repainted nothing, so the cursor
 * only jumped when the pointer happened to cross into another menu row and the
 * menu redrew.  Worse, a modal opened by Enter was live in state and absent from
 * the screen, so the operator pressed Enter again and the invisible modal took
 * it: in the Snapshot Manager that turned "overwrite this snapshot" into "load
 * this snapshot".  A frame the user cannot see is not a cheap frame.
 *
 * Two columns, one table, so the gate and the draw loop cannot drift: adding an
 * element without a `state` fails to compile rather than going invisible.
 * (2026-07-29; the gate itself came in 667c910.) */
typedef rect_t (*post_draw_fn_t)(surface_t *);
typedef UINT64 (*post_state_fn_t)(void);

static struct post_draw_s {
    post_draw_fn_t  fn;
    post_state_fn_t state;
    rect_t          prev_rect;
} post_draws[] = {
    { ui_mscreen_draw_onto,           ui_mscreen_state_token, {0, 0, 0, 0} },   /* first: the picture under the rest */
    { ui_modal_draw_onto,             ui_modal_state_token,  {0, 0, 0, 0} },
    { ui_toast_draw_onto,             ui_toast_state_token,  {0, 0, 0, 0} },
    { ui_volbar_draw_onto,            ui_volbar_state_token, {0, 0, 0, 0} },
    { ui_paused_indicator_draw_onto,  ui_paused_state_token, {0, 0, 0, 0} },
    { ui_rec_indicator_draw_onto,     ui_rec_state_token,    {0, 0, 0, 0} },
    { ui_draw_cursor_onto,            ui_cursor_state_token, {0, 0, 0, 0} },
};
#define POST_DRAW_N (sizeof(post_draws) / sizeof(post_draws[0]))

/* §v3d — the guest frame straight from the guest GPU's buffer (render/ext_scanout.h): imported into this GL context
 * and drawn by the postfx shader with the cursor plane; the CPU surface is not read.  Only on a passthrough frame (no
 * host overlay to composite — those draw on the CPU surface) whose size is the scanout's.  FALSE = draw the surface. */
static UINT32       g_ext_gen, g_ext_cur_gen = ~0u;
static ext_cursor_t g_ext_cur;
static BOOLEAN present_ext(const surface_t *out, UINT32 fbw, UINT32 fbh)
{
    ext_scanout_t s;
    if (!ext_scanout_get(g_ext_gen, &s)) return FALSE;
    if (s.w != out->used.w || s.h != out->used.h) { if (s.fd >= 0) close(s.fd); return FALSE; }
    unsigned tex = 0; UINT32 tw = 0, th = 0;
    BOOLEAN ok = gl_dmabuf_bind(&s, &tex, &tw, &th);       /* takes s.fd */
    g_ext_gen = s.gen;
    if (!ok) return FALSE;
    BOOLEAN ch = ext_scanout_get_cursor(g_ext_cur_gen, &g_ext_cur);
    if (ch) g_ext_cur_gen = g_ext_cur.gen;
    gl_postfx_draw_ext(tex, tw, th, s.x, s.y, s.w, s.h, TRUE, s.y_flip, &g_ext_cur, ch, fbw, fbh);
    ext_scanout_mark_shown();
    return TRUE;
}

/* §passthrough — 이번 프레임에 post-compositor 요소가 하나라도 그리나?
 *
 * 케이스 1 (게스트만, 합성 없음) 판정의 핵심이다.  「그렸나」가 아니라 「그릴
 * 건가」를 그리기 «전» 에 물어야 한다 — 사후에 알면 이미 게스트 버퍼에 박은
 * 뒤다.
 *
 * 세 요소(modal/toast/cursor)는 state token 이 «안 그림 = 0» 규약이라 그대로
 * 쓰고, [PAUSED] 표시기만 토큰이 모드 자체라 전용 술어를 쓴다.
 *
 * ★prev_rect 검사가 같이 있어야 한다: 요소가 «사라지는» 프레임은 지금 아무도
 * 그리지 않지만 그 자리를 게스트 픽셀로 되돌려야 하므로 합성 경로가 필요하다.
 * 그 프레임을 지나면 prev_rect 이 비어 다음 프레임부터 passthrough 로 간다. */
/* §passthrough — 직전 compose 가 합성을 건너뛰었나.  캡처 도구가 어느 버퍼를
 * 읽어야 하는지 판정하는 데 쓴다: passthrough 프레임에서는 composite_surface 가
 * 갱신되지 않으므로 그걸 찍으면 «화면에 있는 것» 이 아니라 마지막 합성 프레임이
 * 나온다 (정지 화면에서는 우연히 같아 보여서 더 위험하다). */
static volatile int g_last_passthrough;

BOOLEAN present_output_is_published_guest(void)
{
    return __atomic_load_n(&g_last_passthrough, __ATOMIC_ACQUIRE) ? TRUE : FALSE;
}

static BOOLEAN post_overlay_will_draw(void)
{
    if (ui_mscreen_state_token() || ui_modal_state_token() || ui_toast_state_token() || ui_volbar_state_token() || ui_cursor_state_token() || ui_rec_state_token())
        return TRUE;
    if (ui_paused_indicator_visible())
        return TRUE;
    for (UINTN i = 0; i < POST_DRAW_N; i++)
        if (post_draws[i].prev_rect.w > 0)
            return TRUE;
    return FALSE;
}

/* Fold of every element's state — the value the gate compares frame to frame. */
static UINT64 post_overlay_token(void)
{
    if (ui_switcher_active()) return ui_switcher_token();
    if (logscreen_active()) return logscreen_token();
    UINT64 t = 1;
    for (UINTN i = 0; i < POST_DRAW_N; i++)
        t = t * 1000003u + post_draws[i].state();
    return t;
}

/* Averaged from the machine's picture (its VGA is 4:3 whatever its pixels are: filled to 4:3), or from the Manager's and
 * other wide ones with the sides cut. */
BOOLEAN present_small(UINT32 *dst, UINT32 w, UINT32 h)
{
    const BOOLEAN own = ui_layer() == LAYER_HYPERVISOR_ONLY && !logscreen_active();   /* (the console has no surface: the machine behind it) */
    surface_t s = own ? hypervisor_surface : gv_present_current();
    BOOLEAN ok = FALSE;
    const UINT32 sw = s.used.w ? s.used.w : s.w, sh = s.used.h ? s.used.h : s.h;
    if (s.pixels && sw >= w / 8 && sh >= h / 8) {
        UINT32 x0 = s.used.x, cw = sw;
        if (sw >= 1024 && sw * 10 > sh * 17) { cw = sh * w / h; x0 += (sw - cw) / 2; }
        for (UINT32 y = 0; y < h; y++) {
            const UINT32 ya = (UINT32)((UINT64)y * sh / h);
            UINT32 yb = (UINT32)((UINT64)(y + 1) * sh / h);
            if (yb <= ya) yb = ya + 1;
            for (UINT32 x = 0; x < w; x++) {
                const UINT32 xa = (UINT32)((UINT64)x * cw / w);
                UINT32 xb = (UINT32)((UINT64)(x + 1) * cw / w), r = 0, g = 0, b = 0, n = 0;
                if (xb <= xa) xb = xa + 1;
                for (UINT32 j = ya; j < yb; j++) {
                    const UINT32 *p = s.pixels + (size_t)(s.used.y + j) * s.stride + x0;
                    for (UINT32 i = xa; i < xb; i++) { const UINT32 c = p[i]; r += c >> 16 & 255; g += c >> 8 & 255; b += c & 255; n++; }
                }
                dst[(size_t)y * w + x] = (r / n) << 16 | (g / n) << 8 | b / n;
            }
        }
        ok = TRUE;
    }
    if (!own) gv_present_release();
    return ok;
}

static void present_compose(BOOLEAN do_flush)
{
    if (!fb.initialized || !seat_mine())
        return;

    /* §multi — the switcher has the screen: as the log below, drawn instead of the machine's picture. */
    if (ui_switcher_active()) {
        const BOOLEAN gl = gl_postfx_active();
        if (gl) host_display_gl_bind();
        if (ui_switcher_present()) {
            ext_scanout_mark_unshown();
            if (do_flush) {
                fb_flush();
                if (gl) host_display_gl_unbind();
            }
            return;
        }
    } else if (ui_switcher_retire()) {
        compositor_invalidate();
        postfx_invalidate();
        logscreen_redraw();
    }

    /* The debug console: the log has the screen, in the display's own pixels, and the machine's renderer — compositor,
     * scaling, AA, CRT, overlays — does not run (render/logscreen.h). */
    if (logscreen_active()) {
        UINT64 p0 = tsc_rdtsc();
        const BOOLEAN gl = gl_postfx_active();
        if (gl) host_display_gl_bind();
        if (logscreen_present()) {
            g_compose_us = 0;
            g_postfx_us  = tsc_to_us(tsc_rdtsc() - p0);
            ext_scanout_mark_unshown();
            if (do_flush) {
                UINT64 f0 = tsc_rdtsc();
                fb_flush();
                g_last_flush_us = tsc_to_us(tsc_rdtsc() - f0);
                if (gl) host_display_gl_unbind();
            }
            return;
        }
    } else if (logscreen_retire()) {
        compositor_invalidate();
        postfx_invalidate();
    }

    composite_layer_t layer = ui_layer();

    /* Present the PUBLISHED guest frame, not guest_surface itself.  The
     * published buffer is always a complete frame, so the compositor's
     * lock-free read (and even its past-MAX_SKIP torn-blit fallback) can no
     * longer catch a half-drawn surface — the ~1 Hz S3 cursor blink was
     * exactly that.  Before the first publish this returns guest_surface. */
    surface_t published = gv_present_current();
    { extern void mouse_phase_pick(UINT32); if (published.seq) mouse_phase_pick(published.seq); }   /* §mouse-ev */
    {   /* §win-follow — the picture the window is for: our POST, Setup before the guest has one, else the guest */
        static BOOLEAN guest_shown;
        UINT32 pw, ph;
        if (layer != LAYER_HYPERVISOR_ONLY) guest_shown = TRUE;
        if (ui_mode() == UI_MODE_BOOT) { if (ui_boot_size(&pw, &ph)) fb_guest_size(pw, ph); }
        else if (!guest_shown) fb_guest_size(hypervisor_surface.used.w, hypervisor_surface.used.h);
        else fb_guest_size(published.used.w, published.used.h);
    }

    /* Publish-gap 복구.  published.dirty 는 "직전 publish 대비" 델타다.
     * vga_render(게스트 vretrace)와 이 함수(호스트 격자)는 명목 주기만 같은
     * 독립 클럭이라 한 compose 사이에 publish 가 2회 이상 낄 수 있고, 그때
     * 최신 published 만 읽으면 중간 프레임의 델타가 소실된다 — postfx 가 그
     * 영역을 backbuf 로 옮기지 않아 dirty-rect 백엔드(DRM CPU 경로)에서 그
     * 자리가 다시 더러워질 때까지 이전 프레임 잔상이 영구히 남는다 (실기
     * 간헐 관측; SDL/GL 은 매 프레임 전체 갱신이라 면역).
     *
     * seq 로 gap 을 재서: gap 1 = 정상 (보정 없음), gap 2 = 건너뛴 한
     * publish 의 델타가 dirty_prev 에 있으므로 union 으로 정확 복구,
     * gap>2 = 소실분을 알 수 없으니 used 전체로 승격 (드묾; 실기 전체 blit
     * ~200 µs).  전부 이 by-value 로컬 스냅샷 위의 연산 — 공유 버퍼에는
     * 쓰지 않는다.  첫 소비는 compositor 의 force_full(첫 프레임/레이어
     * 전환)이 이미 전체를 그리므로 기준만 잡는다. */
    static UINT32 last_pub_seq;
    if (published.seq && published.seq != last_pub_seq) {
        UINT32 gap = published.seq - last_pub_seq;
        if (last_pub_seq && gap >= 2) {
            if (gap == 2 && published.dirty_prev.w > 0
                         && published.dirty_prev.h > 0) {
                rect_t *d = &published.dirty, *p = &published.dirty_prev;
                if (d->w == 0 || d->h == 0) *d = *p;
                else {
                    UINT32 x0 = (d->x < p->x) ? d->x : p->x;
                    UINT32 y0 = (d->y < p->y) ? d->y : p->y;
                    UINT32 x1 = (d->x + d->w > p->x + p->w) ? d->x + d->w
                                                            : p->x + p->w;
                    UINT32 y1 = (d->y + d->h > p->y + p->h) ? d->y + d->h
                                                            : p->y + p->h;
                    d->x = x0; d->y = y0; d->w = x1 - x0; d->h = y1 - y0;
                }
            } else if (gap > 2) {
                published.dirty = published.used;
            }
            /* 계측: 실기 잔상 재현/부재를 이 이벤트 발생과 대조하기 위한
             * 로그 (PRESENT_LOG 를 켠 판만 · 2026-12-31 사용자: 게스트가 화면보다 자주 그리면 늘 생기는 일이고
             * 위 보정으로 무해하다).  처음 몇 번 + 이후 희석해서만 찍는다. */
            static UINT32 gap_events;
            static int say = -1;
            if (say < 0) { const char *e = getenv("PRESENT_LOG"); say = e && *e && *e != '0'; }
            gap_events++;
            if (!say) { }
            else if (gap_events <= 8 || (gap_events & 0xFF) == 0)
                serial_printf("[present] pub-gap=%d (#%d) dirty %s\n",
                              (UINT64)gap, (UINT64)gap_events,
                              (gap == 2) ? "union(prev)" : "promoted-full");
        }
        last_pub_seq = published.seq;
    }

    /* §passthrough (케이스 1) — 합성할 호스트 출력이 하나도 없으면 게스트
     * 프레임을 «그대로» 내보낸다.  composite 로 한 번 옮기던 전면 복사가 통째로
     * 사라진다 (800x600 이면 프레임당 1.9 MB).
     *
     * 이게 성립하는 건 §swap 덕이다: published 슬롯은 presenter 가 잡고 있는
     * 동안 발행자가 고르지 않으므로, out.pixels 가 그 버퍼를 가리켜도 렌더러가
     * 밑에서 다시 쓰지 않는다.  게시가 복사이던 시절엔(그리고 지금도 copy 모드
     * 에서는) 두 버퍼뿐이라 그 보장이 없어 얕은 별칭이 찢김을 뜻했다 — 그래서
     * copy 모드는 예전 경로 그대로 둔다.
     *
     * 나머지 두 케이스는 손대지 않는다: 케이스 2(게스트 위 호스트 합성)는 복사
     * 후 덧그리기가 필요하고, 케이스 3(전체화면 호스트 앱)은 hypervisor dirty 를
     * 그대로 postfx 로 흘려 부분 갱신을 살리는 경로다. */
    surface_t output;
    BOOLEAN passthrough = guest_present_swap_mode()
                       && layer == LAYER_GUEST_ONLY
                       && published.pixels
                       && published.used.w > 0 && published.used.h > 0
                       && !post_overlay_will_draw();

    UINT64 c0 = tsc_rdtsc();
    __atomic_store_n(&g_last_passthrough, passthrough ? 1 : 0, __ATOMIC_RELEASE);
    if (passthrough) {
        output = published;         /* 얕게 — 픽셀은 게시 버퍼 그대로 */
        /* 이 프레임 동안 composite_surface 는 갱신되지 않는다.  다음에 합성
         * 경로로 돌아올 때 전량 재구성하게 예약해 둔다. */
        compositor_invalidate();
    } else {
        (void)compositor_build_frame(&published, &hypervisor_surface,
                                     &output, layer);
    }
    g_compose_us = tsc_to_us(tsc_rdtsc() - c0);

    /* Stage-2 invariant check 는 race-free 한 위치 (compositor 의 lock
     * 윈도우 안, blit 직후) 로 옮겨갔다 — compositor.c 의 inline 비교
     * 참조. */

/* Post-compositor overlay 순서 (아래→위):
     *   1. Modal 박스 (ACTIVE + visible 일 때만)
     *   2. Toast (어느 mode 에서든 visible 일 때)
     *   3. Paused indicator (PAUSED_NO_UI / ACTIVE-from-PAUSED 일 때)
     *   4. Cursor (ACTIVE 한정)
     *
     * 각 draw 함수는 자기 그린 픽셀 rect 를 리턴, 안 그렸으면 {0}.
     * orchestrator 가 element 별 prev_rect 를 들고 prev∪cur 영역을
     * output.dirty 에 union 한다 — compositor 가 출력한 source dirty
     * 만으로는 post-compositor pixel 이 fb 에 안 옮겨지고 (보이지 않음),
     * disappear/move 시엔 잔상 남는 두 케이스 모두 이 패턴이 해결.
     *
     * 새 post-compositor element 추가 = 함수 작성 (rect 리턴) + 아래 배열에
     * 한 줄.  prev_rect / dirty 마킹 / disappear 처리는 자동. */
    for (UINTN i = 0; !passthrough && i < POST_DRAW_N; i++) {
        rect_t cur = post_draws[i].fn(&output);
        if (post_draws[i].prev_rect.w > 0)
            surface_dirty_mark_rect(&output,
                                    post_draws[i].prev_rect.x,
                                    post_draws[i].prev_rect.y,
                                    post_draws[i].prev_rect.w,
                                    post_draws[i].prev_rect.h);
        if (cur.w > 0)
            surface_dirty_mark_rect(&output, cur.x, cur.y, cur.w, cur.h);
        post_draws[i].prev_rect = cur;
    }

    /* 확대 / AA / CRT 를 GPU 가 할 수 있으면 GPU 로.  두 경로는 같은
     * 정책 (render/scale_geom.h) 을 읽고 같은 화면을 만든다 — 다른 건
     * 픽셀 루프가 도는 곳뿐.  백엔드가 GL 컨텍스트를 못 올렸으면
     * gl_postfx_active() 가 FALSE 라 CPU 경로가 그대로 돈다. */
    UINT64 p0 = tsc_rdtsc();
    BOOLEAN ext_drawn = FALSE;
    if (gl_postfx_active()) {
        host_display_gl_bind();
        if (passthrough && !gl_postfx_verify_enabled()) ext_drawn = present_ext(&output, fb.width, fb.height);
    }
    if (!ext_drawn) ext_scanout_mark_unshown();         /* the producer reads back at full rate again */
    if (!ext_drawn && gl_postfx_active()) {
        /* verify 모드에서는 CPU 경로도 같은 프레임에 돌려 fb.backbuf 를
         * 채워두고 (아래 gl_postfx_verify 의 비교 대상), 그 다음 GPU 로
         * 그린다.  두 경로가 같은 output 을 읽으므로 소스가 정의상 동일. */
        if (gl_postfx_verify_enabled()) {
            /* 두 경로를 "같은 입력, 같은 알고리즘" 으로만 비교하려면 CPU
             * 쪽도 전체를 다시 그리게 해야 한다.  CPU 는 평소 dirty rect
             * 만 갱신하고 나머지는 직전 프레임 픽셀을 재사용하는 반면
             * GPU 는 매 프레임 전체를 그리므로, 그대로 두면 "증분 갱신
             * 정책의 차이" 가 "스케일/CRT 계산의 차이" 로 오인된다. */
            surface_dirty_mark_rect(&output, 0, 0,
                                    output.used.w, output.used.h);
            postfx_blit(&output);
        }
        gl_postfx_draw(&output, fb.width, fb.height);
        if (gl_postfx_verify_enabled())
            gl_postfx_verify(&output, fb.draw, fb.draw_stride, fb.width, fb.height);
    } else if (!ext_drawn) {
        postfx_blit(&output);
    }
    g_postfx_us = tsc_to_us(tsc_rdtsc() - p0);   /* §frame-split — 확대+AA+CRT */

    /* dirty reset: 합성에 실제 쓰인 source surface 의 dirty 만 클리어.
     * 다른 surface 는 다음 layer 전환 때까지 dirty 유지가 필요. */
    switch (layer) {
    case LAYER_OVERLAY:
    case LAYER_OVERLAY_CORNER_TR:
        /* composite_surface 는 compositor 가 매번 dirty=full 로 재생성.
         * guest/hypervisor 원본은 합성 소스이므로 각자의 dirty 관리자가
         * 유지한다. */
        break;
    case LAYER_HYPERVISOR_ONLY:
        surface_dirty_reset(&hypervisor_surface);
        break;
    case LAYER_GUEST_ONLY:
    default:
        /* guest_surface.dirty 소비는 compositor_build_frame 가 자기
         * rendering-lock 안에서 atomic 하게 처리.  여기서 다시 reset 하면
         * lock 해제 후 postfx 단계 도중 fire 한 vga_render 의 마크까지
         * wiping 되어 다음 frame 의 dirty 가 누락된다. */
        break;
    }

    /* §frame-scan — 「어느 «띠» 가 실제로 움직이나」를 화면에서 훑는다.
     *
     * 행 하나만 재면, 행을 잘못 고를 때 「아무것도 안 움직인다」는 답을 준다 —
     * 실제로 그렇게 헛다리를 짚었다(행 100, 368 프레임 전부 shift=0).
     * 그리고 움직이는 것이 CRTC 패닝이 아니라 소프트웨어 블릿이면 [scroll] 에는
     * 아예 안 나타난다.  그래서 화면 전체를 밴드로 잘라 각 밴드의 프레임간 이동량을
     * 같이 찍는다.  판정 채널은 중간 표현이 아니라 산출물이어야 한다.
     * 가로 이동만 잰다 — 세로 스크롤은 '.' 으로만 보인다.  프레임마다 한 줄이라
     * 시리얼에서 유실될 수 있다: `#n` 에 구멍이 있으면 그 프레임은 못 본 것이다.
     * FRAME_SCAN=<밴드높이>  (예: 32 → 400/32 = 12 밴드; 0·빈 값 = 꺼짐) */
    {
        static int band = -2;
        if (band == -2) {
            const char *e = getenv("FRAME_SCAN");
            band = (e && *e) ? atoi(e) : 0;
            if (band <= 0) band = -1;
        }
        /* ★반드시 `output` 을 읽는다 — composite_surface 가 아니다.
         * 게스트 전용 + swap 모드는 passthrough 라 composite_surface 를 아예
         * 갱신하지 않고 게시 버퍼를 그대로 내보낸다.  거기를 재면 「모든 밴드가
         * 매 프레임 완전 동일」이라는 조용한 거짓말이 나온다(실제로 나왔다). */
        if (band > 0 && output.pixels) {
            enum { PROF_MAX = 2048, NB = 32, SR = 24 };
            static UINT32 prev[NB][PROF_MAX]; static int have_prev;
            UINT32 w = output.used.w ? output.used.w : output.w;
            if (w > PROF_MAX) w = PROF_MAX;
            UINT32 nb = (output.used.h ? output.used.h : output.h) / (UINT32)band;
            if (nb > NB) nb = NB;
            char line[NB * 8 + 64];
            UINT32 li = 0;
            for (UINT32 b = 0; b < nb; b++) {
                UINT32 cur[PROF_MAX];
                for (UINT32 x = 0; x < w; x++) cur[x] = 0;
                for (int r = 0; r < band; r++) {
                    const UINT32 *row = output.pixels +
                        (b * (UINT32)band + (UINT32)r) * output.stride;
                    for (UINT32 x = 0; x < w; x++) {
                        UINT32 p = row[x];
                        cur[x] += (p & 0xFF) + ((p >> 8) & 0xFF) + ((p >> 16) & 0xFF);
                    }
                }
                if (have_prev) {
                    /* ★기준을 «이동 0» 으로 두고 거기서만 개선을 인정한다.
                     * 균일한(검은) 밴드는 모든 시프트의 잔차가 같아서, 처음 후보가
                     * 이기게 짜면 정지를 «-24 이동» 으로 보고한다 — 실제로 그렇게
                     * 찍혔다.  동점은 반드시 0 이 이겨야 한다. */
                    UINT64 d0 = 0;
                    for (UINT32 x = SR; x + SR < w; x += 2) {
                        INT64 a = (INT64)cur[x] - (INT64)prev[b][x];
                        d0 += (UINT64)(a < 0 ? -a : a);
                    }
                    INT32 best_s = 0; UINT64 best_d = d0;
                    for (INT32 sft = -SR; sft <= SR; sft++) {
                        if (sft == 0) continue;
                        UINT64 d = 0;
                        for (UINT32 x = SR; x + SR < w; x += 2) {
                            INT64 a = (INT64)cur[x] - (INT64)prev[b][(UINT32)((INT32)x + sft)];
                            d += (UINT64)(a < 0 ? -a : a);
                        }
                        if (d < best_d) { best_d = d; best_s = sft; }
                    }
                    /* '=' 내용까지 동일(정지) · '.' 변했지만 수평이동 아님 ·
                     * 숫자는 정합된 이동량. */
                    const char *dg = "0123456789";
                    if (li + 8 < sizeof(line)) {
                        if (d0 == 0)            { line[li++] = ' '; line[li++] = '='; }
                        else if (best_s == 0)   { line[li++] = ' '; line[li++] = '.'; }
                        else {
                            INT32 m = best_s < 0 ? -best_s : best_s;
                            line[li++] = (best_s < 0) ? '-' : '+';
                            line[li++] = (m < 10) ? dg[m] : 'X';
                        }
                        line[li++] = '|';
                    }
                }
                for (UINT32 x = 0; x < w; x++) prev[b][x] = cur[x];
            }
            line[li] = 0;
            if (have_prev) {
                /* ★「전부 = 」가 나오면 먼저 물을 것은 밴드가 아니라 «내가 무엇을
                 * 읽고 있나» 다.  면의 크기·passthrough 여부·픽셀 총합을 같이 찍어
                 * 「정지한 화면」과 「빈 버퍼」를 갈라 놓는다. */
                UINT64 tot = 0;
                for (UINT32 b2 = 0; b2 < nb; b2++)
                    for (UINT32 x = 0; x < w; x++) tot += prev[b2][x];
                serial_printf("[frame-scan] #%lu %ux%u used=%ux%u pass=%d sum=%lu %a\n",
                              g_present_seq, (UINT64)output.w, (UINT64)output.h,
                              (UINT64)output.used.w, (UINT64)output.used.h,
                              (INT64)(passthrough ? 1 : 0), tot, line);
            }
            have_prev = 1;
        }
    }

    if (do_flush) {
        UINT64 f0 = tsc_rdtsc();
        fb_flush();
        g_last_flush_us = tsc_to_us(tsc_rdtsc() - f0);
        disp_t_flush(&output);          /* §disp-t — the window's first picture after the take-over */
        { extern void mouse_lat_note_flush(UINT32); mouse_lat_note_flush(published.seq); }
        { extern void mouse_phase_flush(UINT32); mouse_phase_flush(published.seq); }   /* §mouse-scr */
    }

    /* swap/flip 까지 끝난 뒤에 놓는다 — fb_flush 가 GPU 경로에서
     * eglSwapBuffers 를 부르므로 그 전에 떼면 안 된다.  paint-only 일 때는
     * 호출자가 컨텍스트를 계속 쥐고 swap/modeset 을 마저 한다. */
    if (do_flush && gl_postfx_active())
        host_display_gl_unbind();

    /* §swap — 빌려온 게시 슬롯 반납.  ★여기가 마지막이어야 한다: 위의 compose /
     * postfx / flush 가 전부 published.pixels 를 읽는다 (GPU 경로의 업로드까지).
     * 먼저 놓으면 발행자가 그 버퍼를 다음 프레임 그리기용으로 가져간다. */
    gv_present_release();
}

static void present_frame(void) { present_compose(TRUE); }

void present_paint_no_flush(void) { present_compose(FALSE); }


/* §min-interval — is there anything new to put on the display?  A new published
 * guest frame, or (only on layers that actually composite it) a repainted
 * hypervisor overlay.  Checked BEFORE the first submit as well as between loop
 * iterations: the presenter is poked far more often than the guest publishes,
 * and a poke with nothing new must cost nothing rather than re-upload the frame
 * the display already shows. */
static BOOLEAN present_have_new(UINT32 *seq_out)
{
    /* §swap — 여기서는 슬롯을 «잡지» 않는다.  이 함수는 1 kHz 로 불리고 대부분
     * 그릴 게 없다고 답하는데, 잡아 버리면 발행자가 그 슬롯을 피해 회전 폭이
     * 좁아진다.  실제 픽셀을 쓰는 present_compose 만 잡는다. */
    UINT32 nseq = gv_present_seq();
    if (logscreen_active() || ui_switcher_active()) {      /* only the log and its prompt are on the screen */
        if (seq_out) *seq_out = nseq;
        return post_overlay_token() != g_last_overlay_token || fb_geom_gen() != g_last_geom_gen;
    }
    composite_layer_t lyr = ui_layer();
    BOOLEAN overlay_live = (lyr != LAYER_GUEST_ONLY) &&
                           hypervisor_surface.dirty.w && hypervisor_surface.dirty.h;
    if (seq_out) *seq_out = nseq;
    /* Strictly NEWER, not merely different.  guest_pub[] is a two-buffer ring:
     * a reader that catches the flip can see the OTHER buffer's older seq, and
     * an inequality test then reads that as "new content" — which is why the
     * gate opened ~2x per published frame (125-142 passes/s against 62-68 real
     * renders/s), re-uploading frames the display already had. */
    BOOLEAN newer = (INT32)(nseq - g_last_submitted_seq) > 0;
    /* §post-overlay — the third question, and the one this gate was missing:
     * has any post-compositor element changed?  Cursor, modal, toast and the
     * paused indicator are all drawn after this point, so none of them can show
     * up in either term above; see the table's comment for what that cost. */
    BOOLEAN overlay_moved = post_overlay_token() != g_last_overlay_token;
    BOOLEAN geom = fb_geom_gen() != g_last_geom_gen;     /* §win-follow — the window changed size */
    return newer || overlay_live || overlay_moved || geom;
}

static void present_tick(void *arg, UINT64 sched)
{
    (void)sched;
    (void)arg;

    /* Measured before every guard below — this is the call cadence, whether or
     * not this particular call goes on to draw. */
    UINT64 tick_tsc = tsc_rdtsc();
    UINT64 tick_dt_us = g_last_tick_tsc ? tsc_to_us(tick_tsc - g_last_tick_tsc) : 0;
    g_last_tick_tsc = tick_tsc;

    /* ui_tick (input dispatch + 메뉴 상태 갱신) 은 이 호출이 그리기로 이어지든
     * 아니든 매번 보장한다 — 입력 응답성이 새 프레임 유무에 걸리면 안 된다.
     * 무거운 present_frame 만 아래 §poke-checked 게이트를 통과해야 돈다. */

    if (__sync_lock_test_and_set(&presenting, 1)) {
        /* Reentrancy — 직전 그리기가 아직 진행 중.  이 fire 는 자동 skip
         * 으로 카운트.  ui_tick 은 다른 path (직전 그리기를 들고 있는
         * 그 호출 자신) 가 이미 호출 중이라 여기서 또 호출하면 race. */
        __sync_fetch_and_add(&g_skips_reent, 1);
        return;
    }

    /* Bring the display backend online on this (present worker) thread before
     * the present_frame gate — no-op on bare metal (GOP up in host_init), the
     * lazy SDL/DRM window creation on the Linux entry (§5.4). */
    host_display_ensure();

    /* UI 이벤트 큐 드레인 + 메뉴 상태 업데이트 + 필요 시 hypervisor_surface
     * redraw.  catch-up 이든 정상 frame 이든 매 tick 호출. */
    ui_tick();
    ui_toast_tick();
    if (!seat_mine()) {                           /* §multi — another program has the screen: nothing to draw */
        __sync_lock_release(&presenting);
        return;
    }
    ui_switcher_tick();

    /* Pre-GPU-driver gap: while efifb is up but the GPU DRM isn't promoted yet, hold
     * the POST composite off — leave the kernel's own boot console (console=tty0)
     * visible in the gap.  splash_tick() is a weak no-op now (the boot splash was
     * dropped); the vintage POST is the Phase-2 DRM screen. */
    if (host_display_in_splash()) {
        host_display_splash_tick();
        __sync_lock_release(&presenting);
        return;
    }

    if (g_worker_suspended && ui_switcher_active()) {     /* over a machine's POST too */
        static UINT64 shown;
        const UINT64 t = ui_switcher_token();
        if (t != shown) { shown = t; present_frame(); }
        __sync_lock_release(&presenting);
        return;
    }
    if (g_worker_suspended) {     /* POST phase: main owns rendering via present_now */
        __sync_lock_release(&presenting);
        return;
    }

    /* §dual-head — guest Monitor-2's own host output (DESIGN-DUAL-HEAD §4.1): its
     * frames come from card 1, on card 1's clock, so it is asked every poke — not
     * behind the main display's «anything new?» gate below, which watches card 0.
     * Under `presenting`, so it never overlaps the main frame's use of the GL
     * context.  A no-op without a second head. */
    host_display_head2_tick();

    /* §vsync-paced — the host frame rhythm belongs to the HOST DISPLAY, not to a
     * free-running timer.  fb_flush() blocks until the display has taken the
     * frame (SDL_RenderPresent with PRESENTVSYNC; DRM page-flip completion), so
     * the loop paces itself: finish a frame, submit, and the wait inside the
     * submit IS the wait for the next refresh.
     *
     * The old absolute grid (g_next_due_tsc at PRESENT_INTERVAL_US) fought that
     * wait: a submit that blocked 6-10 ms on vsync pushed the next slot past its
     * deadline, so the measured submit interval swung 16.7 -> 34 ms and the
     * screen held a frame for two refreshes.  Timer ticks now only POKE the
     * loop; a poke that arrives while the previous submit is still waiting is
     * dropped by the `presenting` guard above, which is exactly right.
     *
     * A floor keeps a non-blocking backend (vsync off / headless) from spinning:
     * if the previous submit returned faster than the floor, wait out the rest. */
    UINT64 now_tsc = tsc_rdtsc();

    /* How long the screen has held the same frame.  This is IDLE, not loss.
     *
     * It used to be called `missed` and was computed as
     *     (time since last submit) / refresh - 1
     * i.e. "how many refreshes went by with nothing new".  A static screen makes
     * that number grow without bound — a Setup screen left alone for six seconds
     * reported `missed=361` — and the log below was gated on `missed >= 2`, so
     * every redraw that followed any idle printed a line.  On a screen that
     * changes once a second (the RTC clock) that is a line per second, forever,
     * each claiming hundreds of lost frames that never existed.  Nothing was
     * lost: there was nothing to draw.  The name made a healthy presenter look
     * broken, and this is what a reader chases first. */
    UINT64 idle_ms = g_last_submit_tsc
                   ? tsc_to_us(now_tsc - g_last_submit_tsc) / 1000 : 0;

    UINT32 sk_reent  = __sync_lock_test_and_set(&g_skips_reent, 0);

    /* draw_dt = time since the last frame we actually DREW.  The stamp is taken
     * after the §poke-checked gate below, not here: this function runs 1000x/s
     * and returns at the gate ~997 of those, so stamping on entry made draw_dt a
     * duplicate of tick_dt (measured: identical in 63/63 log lines) and hid the
     * real draw cadence.  Only the delta is computed here — the value it is
     * computed against must survive the pokes that draw nothing. */
    UINT64 draw_dt_us = g_last_draw_tsc ? tsc_to_us(tick_tsc - g_last_draw_tsc) : 0;

    /* §poke-checked — one submit per poke, never a loop.  The presenter is a
     * 1 ms HOST timer (like the i8042 pacer): each poke asks "is there anything
     * new?", and if not it returns at once, so a static screen costs a check.
     * The heavy part (compose + postfx + upload, 6-12 ms) runs on this entry's
     * own worker thread, so it never blocks the wheel or the vCPU.
     *
     * An earlier revision looped here until the backend stopped pacing us; that
     * held the `presenting` re-entrancy guard across many frames, which anything
     * waiting for the worker to go idle (present_pause_worker) then spun on. */
    UINT64 enter_tsc = tsc_rdtsc();
    g_last_flush_us = 0;
    {   /* §5.4.1 — ★틱이 먼저, 콘텐츠는 그 «안에서» 묻는다.
         *
         * 순서가 뒤집혀 있었다: 콘텐츠부터 물으면 빈 슬롯이 **소비되지 않고**, 슬롯이
         * 지난 뒤 콘텐츠가 도착하는 순간 그려 버린다.  그러면 그리기 위상이 다시
         * 생산자를 따라가고 draw_dt 가 주기의 배수에서 벗어난다(실측: 14~30 ms 로
         * 퍼짐).  슬롯은 콘텐츠 유무와 무관하게 흘러야 하고, 빈 슬롯은 그냥 비운 채
         * 다음 배수로 넘어가야 한다.
         *
         * 대가: sink 질의(DRM 은 poll(0))가 그릴 게 없는 poke 에서도 돈다 — 1 kHz 에
         * 논블로킹 poll 하나, 측정 가능한 부하가 아니다. */
        g_last_sink = fb_present_sink_state();
        if (g_last_sink == PRESENT_SINK_BUSY) {
            /* 디스플레이가 직전 프레임을 아직 들고 있다 = 아직 슬롯이 아니다.  지금
             * 합성해 봐야 그 결과는 fb_flush 의 copy 단계에서 버려진다 — §5.4.1 5번
             * 「버릴 프레임은 합성 «전에» 버린다」가 가리키는 지점이 여기다. */
            fb_pump_events();
            __sync_lock_release(&presenting);
            return;
        }
        if (g_last_sink == PRESENT_SINK_UNKNOWN) {
            /* 신호가 없는 축 — 호스트 주기 격자가 슬롯을 연다.  «주기만» 대신한다:
             * 맞출 위상 자체가 없으므로 찢김 안전은 여기서 얻을 수 없고, 얻는 것은
             * 균등한 표시 리듬뿐이다 (§5.4.1 「두 vblank」). */
            g_last_period_us = present_period_us();
            if (present_grid_due(tick_tsc)) g_slot_open_tsc = tick_tsc;
            if (!g_slot_open_tsc) {
                fb_pump_events();
                __sync_lock_release(&presenting);
                return;
            }
        } else {
            /* READY — flip 완료 이벤트가 곧 틱이다.  여기에 격자를 «겹치면» 주기가
             * 미세하게 어긋난 두 시계가 맞물려 주기적으로 한 장씩 흘린다 —
             * 667c9107 이 실측한 그 실패다.  두 틱 소스는 배타로 둔다. */
            g_last_period_us = 0;
            /* §late-pick — the display is free, but the slot is the next flip
             * deadline, not now: compose just before it so the newest guest frame
             * makes the coming vblank (fb.h).  Same clock as the event, no grid. */
            if (!fb_present_slot_open()) {
                fb_pump_events();
                __sync_lock_release(&presenting);
                return;
            }
        }

        /* 슬롯은 열렸다.  이 슬롯에 실을 새 내용이 있나?  없으면 (격자 축은 §slot-grace 만큼
         * 더 물어 보고) 비운 채 지나간다 — 격자는 이미 전진했으므로 다음 기회는 다음 배수다. */
        UINT32 nseq = 0;
        if (!present_have_new(&nseq)) {
            if (g_slot_open_tsc && present_slot_expired(tick_tsc, g_last_period_us)) g_slot_open_tsc = 0;
            fb_pump_events();
            __sync_lock_release(&presenting);
            return;
        }

        g_slot_open_tsc = 0;
        g_last_submitted_seq = nseq;
        /* Sampled BEFORE the compose, so a change that lands while we are
         * drawing is not swallowed — it re-opens the gate on the next poke
         * instead of being credited to the frame that missed it. */
        g_last_overlay_token = post_overlay_token();
        g_last_geom_gen = fb_geom_gen();
    }

    g_last_draw_tsc = tick_tsc;      /* stamped only on a real draw — see draw_dt */
    fb_present_compose_begin();      /* §late-pick — the cost the slot must cover starts here */
    present_frame();
    g_last_submit_tsc = tsc_rdtsc();
    UINT64 dur_us = tsc_to_us(g_last_submit_tsc - enter_tsc);
    g_present_seq++;

    /* skip 을 유발할 만큼 느린 프레임만 기록 — 정상 상태에서는 조용하다.
     *
     * 정상 프레임을 300 틱마다 찍던 [present-hb] 하트비트는 제거했다.  그것은
     * 이상 프레임에 비교 기준을 대주려고 둔 것이었고, 기준이 필요했던 이유는
     * 어느 항이 비정상인지 몰랐기 때문이다.  지금은 안다 — 원인 세 가지가
     * 규명됐고 (회계 오류 / 전체 프레임 복사 / 블로킹 flush), 아래 분해가
     * 그 자리를 그대로 짚는다.  상시 로그로 남길 이유는 사라졌다. */
    /* §present-log-every — `PRESENT_LOG=<n>` 이면 **예산과 무관하게** n 프레임마다
     * 찍는다 (기본 0 = 예전대로 초과 프레임만).  `PRESENT_LOG=over` 는 아래
     * §present-log-coalesce 의 축약을 끈다.
     *
     * 왜 필요한가: 이 줄은 「예산을 넘긴 프레임」에만 나오도록 되어 있어서, 구성을
     * 바꿔 가며 비교하려 할 때 **빠른 구성은 숫자가 아예 안 나온다**.  «텍스트 vs
     * VBE» × «Integer x1 vs Stretch+CRT+AA» × «SDL vs DRM» 처럼 양극단을 표로 놓고
     * 봐야 하는 조사에서는 그게 곧 비교 불가를 뜻한다 — 느린 칸만 보이면 「무엇이
     * 비싼가」가 아니라 「무엇이 예산을 넘겼나」밖에 못 읽는다. */
    static int log_every = -1, log_all;
    if (log_every < 0) { const char *e = getenv("PRESENT_LOG");
                         log_all   = (e && strcmp(e, "over") == 0);
                         log_every = (e && *e && !log_all) ? atoi(e) : 0; }
    BOOLEAN forced = (log_every > 0) && (g_present_seq % (UINT64)log_every) == 0;

    /* §present-log-coalesce — 「예산 초과 = 이상」은 초과가 «드물 때만» 참이다.
     *
     * qrun / make new-qemu 는 디스크 계열 시나리오용 실험 하니스라 원천적으로
     * 느리고, 게스트가 윈도우 정도만 돌려도 초과가 정상 상태가 된다.  그러면 이
     * 줄이 초당 수십 개씩 나와 «로그를 읽는 일» 자체를 막는다 — 진단 도구가
     * 진단을 방해하는 자리다.  프레임 스킵 자체는 그 환경에서 감당 가능한 것이고,
     * 우리가 줄여야 하는 건 스킵이 아니라 줄 수다.
     *
     * 그래서 «없앤다» 가 아니라 «묶는다»:
     *   · 처음 PRESENT_LOG_VERBATIM 개는 그대로 — 분해가 처음 한 번은 온전히
     *     보여야 하고, 국면이 시작되는 지점이 거기다
     *   · 그 뒤로는 PRESENT_LOG_SUMMARY_MS 마다 한 줄.  요약은 «건수» 만이 아니라
     *     그 구간 **최악 프레임의 분해 전체**를 싣는다 — 건수만 있으면 「많이
     *     넘겼다」는 알아도 「무엇이 비쌌나」는 못 읽는다
     *   · PRESENT_LOG=over 면 예전처럼 초과 프레임마다 (이분 중일 때 쓴다)
     *
     * PRESENT_LOG=<n> 의 강제 줄은 이 축약을 타지 않는다 — 명시적 요청이다. */
    BOOLEAN over = (PRESENT_INTERVAL_US && dur_us > PRESENT_INTERVAL_US) || sk_reent;

    /* 이 구간에 쌓인 초과 프레임들.  worst 는 «최악 한 프레임» 의 스냅샷. */
    static UINT64 ob_n, ob_reent, ob_since_tsc;
    static struct { UINT64 seq, dur, flush, drain, copy, submit, kb, mbs,
                           compose, postfx, draw_dt; } ob_worst;
    static UINT32 verbatim_left = PRESENT_LOG_VERBATIM;

    UINT64 cb0 = fb_flush_copy_bytes;
    UINT64 mbs0 = (cb0 && fb_flush_copy_us)
                ? (cb0 * 1000000ULL) / (fb_flush_copy_us * 1048576ULL) : 0;

    if (over && !forced && !log_all && verbatim_left == 0) {
        if (!ob_n) ob_since_tsc = g_last_submit_tsc;
        ob_n++;
        ob_reent += sk_reent;
        if (dur_us > ob_worst.dur) {
            ob_worst.seq = g_present_seq; ob_worst.dur = dur_us;
            ob_worst.flush = g_last_flush_us; ob_worst.drain = fb_flush_drain_us;
            ob_worst.copy = fb_flush_copy_us; ob_worst.submit = fb_flush_submit_us;
            ob_worst.kb = cb0 / 1024ULL; ob_worst.mbs = mbs0;
            ob_worst.compose = g_compose_us; ob_worst.postfx = g_postfx_us;
            ob_worst.draw_dt = draw_dt_us;
        }
    }

    /* 구간이 찼으면 요약을 낸다.  ★게이트 «밖» 에서 판정한다 — 초과가 멎으면
     * 마지막 구간이 다음 초과 프레임까지 로그에 안 나오게 된다. */
    if (ob_n && tsc_to_us(g_last_submit_tsc - ob_since_tsc)
                    >= (UINT64)PRESENT_LOG_SUMMARY_MS * 1000ULL) {
        UINT64 span_ms = tsc_to_us(g_last_submit_tsc - ob_since_tsc) / 1000ULL;
        serial_printf("[present] over-budget %d frames / %d ms (reent=%d) — worst "
                      "#%d dur=%d us (flush=%d: drain=%d copy=%d submit=%d) "
                      "copy_kb=%d mb_s=%d compose=%d postfx=%d draw_dt=%d\n",
                      ob_n, span_ms, ob_reent,
                      ob_worst.seq, ob_worst.dur, ob_worst.flush, ob_worst.drain,
                      ob_worst.copy, ob_worst.submit, ob_worst.kb, ob_worst.mbs,
                      ob_worst.compose, ob_worst.postfx, ob_worst.draw_dt);
        ob_n = 0; ob_reent = 0;
        ob_worst.dur = 0;
    }

    if (forced || (over && (log_all || verbatim_left > 0))) {
        if (over && !forced && verbatim_left) verbatim_left--;
        /* Gate on a REAL problem, which is what the comment above always meant:
         * this frame blew the refresh budget, or a poke was dropped because the
         * presenter was still busy (sk_reent — that one IS a genuine loss).
         * Idle is reported as context, never as a trigger. */
        /* §copy-bytes — 시간 옆에 «얼마나 옮겼나» 와 그 대역을 같이 싣는다.  시간만
         * 보면 «느린 메모리» 와 «많은 양» 이 구별되지 않는다: 스캔아웃 버퍼는 보통
         * WC/PCI 매핑이라 수백 MB/s 밖에 안 나오고, 그러면 후처리(AA·CRT)를 아무리
         * 켜도 이 칸만 안 변하는 비대칭이 생긴다.  대역이 로그에 있으면 그 가설이
         * 스스로 검증된다 — 수백 MB/s 면 메모리 대역, 그보다 훨씬 빠른데 느리면
         * 원인은 다른 데 있다. */
        UINT64 cb = cb0, mbs = mbs0;
        serial_printf("[present] #%d dur=%d us (flush=%d us: drain=%d copy=%d submit=%d) "
                      "copy_kb=%d mb_s=%d compose=%d postfx=%d "
                      "tick_dt=%d draw_dt=%d idle=%d ms reent=%d sink=%a period=%d "
                      "since_vbl=%d vbl_gap=%d\n",
                      (UINT64)g_present_seq, (UINT64)dur_us, (UINT64)g_last_flush_us,
                      fb_flush_drain_us, fb_flush_copy_us, fb_flush_submit_us,
                      cb / 1024ULL, mbs, g_compose_us, g_postfx_us,
                      tick_dt_us, draw_dt_us, (INT64)idle_ms, (INT64)sk_reent,
                      g_last_sink == PRESENT_SINK_READY ? "ready" : "nosig",
                      (UINT64)g_last_period_us,
                      fb_flush_since_vbl_us, fb_flush_vbl_gap);
    }

    __sync_lock_release(&presenting);
}

void present_now(void)
{
    /* Wait out any in-flight periodic present, then hold the guard
     * ourselves so a parallel tick doesn't enter while we render. */
    UINT64 t0 = tsc_rdtsc();
    while (presenting)
        __asm__ volatile("pause");
    if (__sync_lock_test_and_set(&presenting, 1))
        return;

    /* ★POST 국면의 그리기는 전부 이 경로다 (present_tick 은 g_worker_suspended
     * 에서 되돌아간다).  그런데 여기는 draw 스탬프도 로그도 없었다 — 그래서
     * 「POST 화면이 갱신됐나」가 로그로 답이 안 되는 상태였고, 정지를 눈으로만
     * 보고해야 했다.  스탬프를 여기서도 찍어 draw_dt 가 국면을 넘어 이어지게
     * 하고, 예산을 넘긴 그리기는 그 자리에서 말하게 한다. */
    UINT64 t1  = tsc_rdtsc();
    UINT64 gap = g_last_draw_tsc ? tsc_to_us(t1 - g_last_draw_tsc) : 0;
    present_frame();
    UINT64 end = tsc_rdtsc();
    UINT64 dur = tsc_to_us(end - t1);
    g_last_draw_tsc = end;

    UINT64 wait = tsc_to_us(t1 - t0);
    if (dur > PRESENT_INTERVAL_US || wait > 1000 ||
        (gap && PRESENT_INTERVAL_US && gap > 4 * PRESENT_INTERVAL_US))
        serial_printf("[present] now: gap=%d us wait=%d us dur=%d us\n",
                      (UINT64)gap, (UINT64)wait, (UINT64)dur);

    __sync_lock_release(&presenting);
}

void present_force_in_callback(void)
{
    /* Reentrant from inside ui_tick → snapshot_save → progress_callback.
     * 자기 자신이 이미 presenting lock 잡고 있어서 present_now 의 try-lock
     * 또는 busy-wait 이 deadlock.  대신 lock 무시하고 present_frame 직접
     * 호출 — single-thread (BSP) 가정이라 다른 호출자와 race 없음.
     * snapshot save/load progress modal 갱신 전용. */
    present_frame();
}

void present_init(void)
{
    /* Idempotent: host_init calls us once at startup.  Guard preserved
     * for safety (was needed by an in-app HARD reset path that is gone;
     * harmless to keep). */
    static int initialized;
    if (initialized) return;
    initialized = 1;

    g_present_handle = timer_register_host(present_tick, NULL, PRESENT_POKE_US);
}

/* §contract: retuning the host presenter to the guest's vretrace cadence is
 * deliberately NOT provided any more — the guest's vsync is a guest-side
 * contract (guest CPU <-> emulated CRTC) and the presenter must stay on the
 * host display's own cadence, taking whatever the newest completed guest frame
 * is.  Kept as a no-op so an old caller cannot silently re-couple them. */
void present_set_vtotal(UINT64 vtotal_us) { (void)vtotal_us; }
