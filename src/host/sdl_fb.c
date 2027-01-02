/*
 * src/host/sdl_fb.c — SDL host-display backend (DEV tier)
 * (DESIGN-LINUX-KVM-PIVOT §5.1 fb.c TRANSFORM, §5.4 display, timer-layer 1c-3).
 *
 * Dev-tier display backend (§5.4: dev=SDL, final=DRM-KMS — the DRM-KMS backend
 * joins this in src/ at phase 5).  Linux-hosted (SDL2), excluded from the
 * freestanding EFI build (SOURCES filter-out in the top Makefile).
 *
 * src/render/fb.c is the GOP/MMIO host-display backend (bare metal) — §5.1
 * classifies it TRANSFORM: keep the fb.h interface, swap the GOP guts for the
 * host platform's display.  This is the dev-box's swap: an SDL window.  The real
 * present path links unchanged — present.c -> compositor.c -> postfx.c writes the
 * composited frame into fb.draw (our malloc backbuffer) and calls fb_flush(),
 * which uploads it to an SDL texture and presents it.  The product's final
 * backend is DRM-KMS (§5 step 5); SDL is the development window (§5 step 4).
 *
 * Threading (§2.4): present_tick is AP-eligible (bsp_only==FALSE), so the timer
 * layer runs it on ONE dedicated worker thread.  Every fb call therefore lands
 * on that single thread — so the whole SDL video subsystem (init, window,
 * renderer, texture, event pump) is created and used on it, with no cross-thread
 * X11 hazard.  fb_sdl_ensure() does the lazy first-call bring-up; ui_stubs.c's
 * ui_tick() (which present_tick calls every tick, before the fb.initialized gate
 * in present_frame) invokes it.  vga_render runs on a *different* worker thread
 * and only writes guest_surface (plain memory) — the guest_surface handoff is
 * lock-free with tearing accepted (§5.1), exactly as on bare metal.
 *
 * Headless fallback: if SDL video can't open (no DISPLAY), fb.initialized stays
 * 0, present_frame no-ops, and the guest still runs — so the batch harness
 * (guest_surface_nonzero verification) works with no window.
 */
#define _GNU_SOURCE
#include "host/runreg.h"
#include "host/seat.h"
#include "host/cpu_pin.h"
#include "render/fb.h"
#include "render/postfx.h"
#include "render/gl_postfx.h"
#include "tools/serial.h"     /* serial_printf — geom dump */
#include "tools/tsc.h"        /* tsc_rdtsc / tsc_to_us — §flush-split 계측 */

#include <SDL2/SDL.h>
#ifndef _WIN32
#include <SDL2/SDL_syswm.h>   /* §xwl-grab */
#include <dlfcn.h>
#endif
#include <stdio.h>
#include <string.h>
#include <stdlib.h>   /* getenv — KBD_GRAB */
#include <unistd.h>

#include "render/guest_view.h"
#include "render/scale_geom.h"
#include "config/setup_cfg.h"
#include "driver/hotkey.h"     /* §mouse-capture — the Release Mouse hotkey's chord in the title */
#include "config/host_cfg.h"   /* §remote-win — Window Size */
#include "ui/ui_boot.h"          /* §win-follow — the POST picture's size */
#include "config/devcfg.h"

/* §dual-head — card 1 (the c1_ copy of the card sources, vmm.mk vga1.o) */
surface_t c1_guest_present_current(void);
void      c1_guest_present_release(void);
UINT32    c1_guest_present_seq(void);

/* input source (sdl_input.c) — translates SDL key/mouse events to the guest. */
void sdl_input_handle_event(const SDL_Event *ev);

fb_state_t fb;

static SDL_Window   *g_win;
static SDL_Renderer *g_ren;
static SDL_Texture  *g_tex;
static SDL_GLContext g_glctx;          /* non-NULL = GPU postfx path */
/* §5.4.1 — 이 축의 present 바닥이 쓸 «호스트 디스플레이 주기».  0 = 조회 실패이고,
 * 그때의 폴백(60 Hz)은 present.c 한 곳에만 둔다. */
static UINT64 g_display_period_us;
UINT64 fb_display_period_us(void) { return g_display_period_us; }
static int           g_tried;          /* attempted bring-up (success or fail) */

/* Host window geometry — the "display" the guest frame is scaled+centered into
 * by postfx.  The SDL window has no monitor behind it, so this size plays the
 * part the KMS mode plays on the appliance: Setup's scaling (integer cap,
 * stretch/fit, CRT, AA) is applied INSIDE it, and the integer factor it can
 * reach is bounded by it.  FB_SIZE=<W>x<H> mimics a given monitor (e.g. a
 * 1600x900 panel).  4:3 default large enough to give text mode (720x400) a 2x
 * integer scale and 320x200 games a 4x.  A malformed value warns and keeps the
 * default — a window that comes up is better than a silent headless run. */
static UINT32 cw, ch;
static void win_size(UINT32 *w, UINT32 *h)
{
    if (!cw) {
        cw = 1440u; ch = 1080u;
        const char *e = getenv("FB_SIZE");
        unsigned ew = 0, eh = 0;
        char tail;
        if (e && *e) {
            if (sscanf(e, "%ux%u%c", &ew, &eh, &tail) == 2 && ew >= 320 && eh >= 200 &&
                ew <= 16384 && eh <= 16384) {
                cw = ew; ch = eh;
            } else {
                printf("[sdl] FB_SIZE='%s' — expected <W>x<H> (e.g. 1600x900); "
                       "keeping %ux%u\n", e, cw, ch);
            }
        }
    }
    *w = cw; *h = ch;
}

/* §remote — the Manager on the host OS (OSA_REMOTE=1): a desktop window named for what it
 * is, sized to the screen it opens on (4:3 at 85 % of its height) unless FB_SIZE says. */
static int remote_on(void) { const char *r = getenv("OSA_REMOTE"); return r && atoi(r) > 0; }
/* the Manager itself — a desktop app (no grab · no capture) — not a machine it runs (§box: a machine keeps them) */
static int remote_mgr(void) { const char *m = getenv("OSA_MANAGER"); return remote_on() && ((m && atoi(m) > 0) || getenv("OSA_SETUP_ONLY")); }
#ifndef _WIN32
/* the title bar · the task list on X11 (Wayland: the .desktop file, by StartupWMClass · Windows: the program's icon) */
#include "host/win_icon.h"
static void win_icon(SDL_Window *w)
{
    SDL_Surface *s = SDL_CreateRGBSurfaceWithFormatFrom((void *)win_icon_argb, 64, 64, 32, 64 * 4, SDL_PIXELFORMAT_ARGB8888);
    if (s) { SDL_SetWindowIcon(w, s); SDL_FreeSurface(s); }
}
#endif

static const char *win_title(void)
{
    static char t[160];
    const char *m = getenv("OSA_MACHINE");
    if (remote_on() && !remote_mgr() && m && *m) { snprintf(t, sizeof t, "%s - OS Adapter", m); return t; }
    const char *st = getenv("OSA_MANAGER_START");                 /* --start: never the Manager */
    if (remote_on() && st && *st) { snprintf(t, sizeof t, "%s - OS Adapter", st); return t; }
    return remote_on() ? "Machine Manager (OS Adapter)" : "OS Adapter (KVM dev-box)";
}
/* §remote-win — the room a desktop window's picture has on display 0 (where SDL_WINDOWPOS_CENTERED puts it): the
 * display's usable area (no taskbar / top panel) less a title bar and frame — the window does not exist yet to ask
 * its borders, and a Windows title bar is thicker than a GNOME one.  The Manager's Window Size list asks it too. */
#define REMOTE_FRAME_W (32u * frame_dpi() / 96u)
#define REMOTE_FRAME_H (64u * frame_dpi() / 96u)
static UINT32 frame_dpi(void)                 /* §win-dpi — Windows draws the frame larger on a 125 · 150 % display */
{
#ifdef _WIN32
    float d = 0;
    if (SDL_GetDisplayDPI(0, NULL, &d, NULL) == 0 && d > 96.0f && d <= 480.0f) return (UINT32)(d + 0.5f);
#endif
    return 96u;
}
/* The log screen's letter size (render/logscreen.h): the desktop's scale, as the frame above. */
UINT32 fb_display_width_mm(void) { return (UINT32)((UINT64)fb.width * 254u / (10u * frame_dpi())); }
BOOLEAN host_window_room(UINT32 *w, UINT32 *h)
{
    SDL_Rect ub;
    if (!SDL_WasInit(SDL_INIT_VIDEO) || SDL_GetDisplayUsableBounds(0, &ub) != 0 ||
        ub.w < 320 + (int)REMOTE_FRAME_W || ub.h < 200 + (int)REMOTE_FRAME_H) return FALSE;
    *w = (UINT32)ub.w - REMOTE_FRAME_W;
    *h = (UINT32)ub.h - REMOTE_FRAME_H;
    return TRUE;
}

/* §win-follow — the window for a (uw × uh) guest picture in a (rw × rh) room → the scale (0 = shrunk to fit). */
static UINT32 follow_size(UINT32 uw, UINT32 uh, UINT32 rw, UINT32 rh, UINT32 *nw, UINT32 *nh)
{
    UINT32 s = rw / uw < rh / uh ? rw / uw : rh / uh, capx = 0;
    switch (postfx_live_cap()) {
    case SCALE_CAP_1X: capx = 1; break;
    case SCALE_CAP_2X: capx = 2; break;
    case SCALE_CAP_3X: capx = 3; break;
    case SCALE_CAP_4X: capx = 4; break;
    default: break;
    }
    if (capx && s > capx) s = capx;
    if (s >= 1) { *nw = uw * s; *nh = uh * s; }
    else if ((UINT64)rw * uh <= (UINT64)rh * uw) { *nw = rw; *nh = (UINT32)((UINT64)rw * uh / uw); }   /* bigger than the screen */
    else { *nh = rh; *nw = (UINT32)((UINT64)rh * uw / uh); }
    return s;
}

/* The size: FB_SIZE · else This Computer Only ▸ Window Size · else (auto) = the Manager: 4:3 at 90 % of the room · a machine:
 * what §win-follow gives its first picture (our POST: 640x350 · 720x400 · no POST drawn: 720x400 text), so the window does not open at one size and jump. */
static void remote_size(void)
{
    const char *e = getenv("FB_SIZE");
    if (!remote_on() || (e && *e) || cw) return;
    const host_cfg_t *hc = host_cfg_get();
    if (hc->win_w && hc->win_h) {
        cw = hc->win_w; ch = hc->win_h;
        printf("[sdl] §remote-win window %ux%u (This Computer Only > Window Size)\n", cw, ch);
        return;
    }
    UINT32 rw, rh;
    if (!host_window_room(&rw, &rh) || rh < 400) return;
    if (!remote_mgr()) {
        UINT32 pw = 720, ph = 400;
        ui_boot_size(&pw, &ph);
        follow_size(pw, ph, rw, rh, &cw, &ch);
        printf("[sdl] §remote-win window %ux%u (auto · follows the guest · room %ux%u)\n", cw, ch, rw, rh);
        return;
    }
    ch = rh * 90u / 100u & ~7u;
    cw = ch * 4u / 3u & ~7u;
    if (cw > rw) { cw = rw & ~7u; ch = cw * 3u / 4u & ~7u; }
    printf("[sdl] §remote-win window %ux%u (auto · room %ux%u)\n", cw, ch, rw, rh);
}

/* A window taller than the room (a fixed Window Size from a bigger screen · FB_SIZE) still keeps its title bar on
 * the screen — Windows places it where asked (a GNOME shell would pull it down), and a title bar above the top
 * edge cannot be grabbed to move it. */
static void remote_keep_title(void)
{
    SDL_Rect ub;
    int x, y, top = 0;
    if (!remote_on() || SDL_GetDisplayUsableBounds(SDL_GetWindowDisplayIndex(g_win), &ub) != 0) return;
    SDL_GetWindowPosition(g_win, &x, &y);
    if (SDL_GetWindowBordersSize(g_win, &top, NULL, NULL, NULL) != 0) top = (int)REMOTE_FRAME_H / 2;
    if (y - top < ub.y) SDL_SetWindowPosition(g_win, x, ub.y + top);
}

/* §win-size — the desktop window (Manager · box runner) can be dragged to any size; the picture is scaled into it
 * by the monitor's own Scaling settings (black around it), the same as into a real monitor.  The size dragged to
 * lasts this run only: the next one opens at This Computer Only ▸ Window Size again (2026-12-06 user). */
static Uint32 win_resizable(void) { return remote_on() ? SDL_WINDOW_RESIZABLE : 0; }

/* §win-follow — Window Size = (auto (Follow Guest)): a machine's window takes the guest picture's size times the largest
 * whole scale that fits the screen it is on (bounded by the monitor's Scale Cap) — a 320x200 game opens big, not as
 * a stamp; a guest bigger than the screen is shrunk to fit, aspect kept.  The Manager has no guest: (auto).
 * A size the guest holds for FOLLOW_SETTLE_MS — a mode set passes through others on its way (text → 640x480 → …). */
#define FOLLOW_SETTLE_MS 250u
static UINT32 g_geom_gen;                     /* fb.width/height changed (present.c draws once more) */
UINT32 fb_geom_gen(void) { return __atomic_load_n(&g_geom_gen, __ATOMIC_ACQUIRE); }
static UINT32 g_gw, g_gh;                     /* the guest picture's size, last seen */
static UINT64 g_gsz_tsc;                      /* when it last changed */
static UINT32 g_fol_w, g_fol_h;               /* the guest size the window was last fitted to (0 = again) */
static int    g_fs_req;                       /* the Full Screen hotkey fired — the window thread acts */
static BOOLEAN follow_on(void) { return remote_on() && !remote_mgr() && !host_cfg_get()->win_w && !getenv("FB_SIZE"); }
void fb_guest_size(UINT32 w, UINT32 h)
{
    if (w < 160 || h < 100 || (w == g_gw && h == g_gh)) return;   /* not a picture (a boot-time 720x1 was seen) */
    g_gw = w; g_gh = h; g_gsz_tsc = tsc_rdtsc();
}
void fb_request_fullscreen(void) { __atomic_store_n(&g_fs_req, 1, __ATOMIC_RELEASE); }

/* The window's picture room on the screen it is on now (as host_window_room for display 0 before it existed). */
static BOOLEAN win_room_here(UINT32 *w, UINT32 *h, SDL_Rect *ub)
{
    int top = 0, left = 0, bottom = 0, right = 0;
    if (SDL_GetDisplayUsableBounds(SDL_GetWindowDisplayIndex(g_win), ub) != 0) return FALSE;
    if (SDL_GetWindowBordersSize(g_win, &top, &left, &bottom, &right) != 0 || top <= 0) {
        top = (int)REMOTE_FRAME_H / 2; left = right = bottom = (int)REMOTE_FRAME_W / 2;
    }
    int rw = ub->w - left - right, rh = ub->h - top - bottom;
    if (rw < 320 || rh < 200) return FALSE;
    *w = (UINT32)rw; *h = (UINT32)rh;
    return TRUE;
}

static void follow_apply(void)
{
    /* full screen · maximized: the user's size — a guest size that changed meanwhile is fitted once it is a window again */
    if (!follow_on() || !g_gw) return;
    if (g_gw == g_fol_w && g_gh == g_fol_h) return;
    BOOLEAN held = (SDL_GetWindowFlags(g_win) & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MAXIMIZED)) != 0;
#ifdef _WIN32
    if (!held) held = osa_win_arranged(g_win) != 0;  /* §win-snap — snapped to a half / quarter (Win+Left …): the user's size too */
#endif
    /* the settle time starts over when it is let go: the desktop is still putting its old size back, over ours (seen on Windows) */
    if (held) { g_gsz_tsc = tsc_rdtsc(); return; }
    if (tsc_to_us(tsc_rdtsc() - g_gsz_tsc) < FOLLOW_SETTLE_MS * 1000u) return;
    UINT32 uw = g_gw, uh = g_gh, rw, rh;
    SDL_Rect ub;
    g_fol_w = uw; g_fol_h = uh;
    if (!win_room_here(&rw, &rh, &ub)) return;
    UINT32 nw, nh, s = follow_size(uw, uh, rw, rh, &nw, &nh);
    int cw0 = 0, ch0 = 0;
    SDL_GetWindowSize(g_win, &cw0, &ch0);
    printf("[sdl] §win-follow guest %ux%u -> window %ux%u (x%u · room %ux%u)\n", uw, uh, nw, nh, s, rw, rh);
    fflush(stdout);
    if ((UINT32)cw0 == nw && (UINT32)ch0 == nh) return;
    SDL_SetWindowSize(g_win, (int)nw, (int)nh);
    /* keep it on the screen: a window that grew past the right / bottom edge moves back in (title bar stays reachable) */
    int x, y, top = 0, left = 0, bottom = 0, right = 0;
    SDL_GetWindowPosition(g_win, &x, &y);
    if (SDL_GetWindowBordersSize(g_win, &top, &left, &bottom, &right) != 0) { top = (int)REMOTE_FRAME_H / 2; left = right = bottom = 0; }
    int nx = x, ny = y;
    if (nx + (int)nw + right > ub.x + ub.w) nx = ub.x + ub.w - (int)nw - right;
    if (ny + (int)nh + bottom > ub.y + ub.h) ny = ub.y + ub.h - (int)nh - bottom;
    if (nx - left < ub.x) nx = ub.x + left;
    if (ny - top < ub.y) ny = ub.y + top;
    if (nx != x || ny != y) SDL_SetWindowPosition(g_win, nx, ny);
}

/* The window has a new size (dragged · followed · full screen): the frame buffer the picture is composed into takes
 * it — on the presenting thread, between frames (fb_pump_events), so no compose is reading the old one. */
static void win_resized(void)
{
    int nw = 0, nh = 0;
    SDL_GetWindowSize(g_win, &nw, &nh);
    if (nw < 1 || nh < 1 || ((UINT32)nw == fb.width && (UINT32)nh == fb.height)) return;
    UINT32 *nb = calloc((size_t)nw * (size_t)nh, sizeof(UINT32));
    if (!nb) return;
    if (!g_glctx) {
        SDL_Texture *t = SDL_CreateTexture(g_ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, nw, nh);
        if (!t) { free(nb); return; }
        if (g_tex) SDL_DestroyTexture(g_tex);
        g_tex = t;
    }
    UINT32 *ob = fb.backbuf;
    fb.backbuf = nb; fb.width = (UINT32)nw; fb.height = (UINT32)nh;
    fb.pixels_per_line = (UINT32)nw; fb.draw = nb; fb.draw_stride = (UINT32)nw;
    cw = (UINT32)nw; ch = (UINT32)nh;
    free(ob);
    __atomic_add_fetch(&g_geom_gen, 1, __ATOMIC_RELEASE);
    printf("[sdl] §win-size window %dx%d\n", nw, nh);
    fflush(stdout);
}

UINT32 fb_color_to_hw(UINT32 c)
{
    /* SDL texture is ARGB8888 with blend NONE; a 0x00RRGGBB pixel displays as
     * opaque RGB.  No swap needed. */
    return c;
}

/* ---- dirty tracking (we upload the whole texture each flush; the malloc
 * backbuffer is persistent so untouched regions stay correct) ---- */
void fb_dirty_mark(UINT32 y, UINT32 h) { (void)y; (void)h; }

void fb_clear(UINT32 color)
{
    if (!fb.draw) return;
    UINT32 hw = fb_color_to_hw(color);
    for (UINT32 y = 0; y < fb.height; y++) {
        UINT32 *row = fb.draw + (UINTN)y * fb.draw_stride;
        for (UINT32 x = 0; x < fb.width; x++) row[x] = hw;
    }
}

/* §flush-split — DRM 백엔드와 «같은 세 칸» 으로 나눠 잰다.
 *
 * 이 백엔드는 그동안 `fb_flush_*_us` 를 하나도 안 채웠다.  그래서 `[present]` 줄의
 * `flush=… (drain/copy/submit)` 이 SDL 축에서는 **전부 0** 이었고, 프레임 스킵이
 * 「텍스처 업로드가 느린가 / vsync 를 기다리는가」로 갈리지 않았다 — 그 축은 눈이
 * 없는 상태였다(2026-08-19).  DRM 쪽 세 칸의 의미에 맞춰 채운다:
 *   copy   = 프레임을 스캔아웃 쪽으로 «넣는» 비용 (SDL_UpdateTexture 업로드)
 *   submit = 디스플레이에 «넘기는» 비용 (RenderCopy+RenderPresent, vsync 대기 포함)
 *   drain  = 이 백엔드엔 대응물이 없다 → 0
 * GL 경로는 swap 하나뿐이라 DRM GL 경로와 같은 규칙으로 copy 에 넣는다(복사는 없으니
 * 바이트는 0 — 그 0 이 「복사가 없다」는 사실을 말한다). */
/* §dual-head (DESIGN-DUAL-HEAD §4.1) — the dev-box's second host monitor is a second
 * window: with a second video card (`video2`), guest Monitor-2 (card 1's published
 * frames) gets a window of its own with Monitor-2's Settings (stretch, scale cap,
 * AA, CRT).  When the main window runs GPU postfx the second window is a GL window
 * drawn with the SAME context — gl_postfx head 1; else an SDL software renderer
 * that only scales (no AA / CRT, as the CPU path has no second head).  Created and
 * drawn on the present thread (host_display_head2_tick).  Closing it — or
 * DUAL_WINDOW=0 — leaves the Switch Guest Monitor hotkey instead. */
static SDL_Window   *g_win2;
static SDL_Renderer *g_ren2;
static SDL_Texture  *g_tex2;
static UINT32        g_tex2_w, g_tex2_h, g_win2_seq;
static int           g_win2_tried, g_win2_gl;
static UINT64        g_win2_pol;           /* Monitor-2's Settings the last draw used */

static void win2_close(void)
{
    if (g_tex2) SDL_DestroyTexture(g_tex2);
    if (g_ren2) SDL_DestroyRenderer(g_ren2);
    if (g_win2) SDL_DestroyWindow(g_win2);
    g_tex2 = NULL; g_ren2 = NULL; g_win2 = NULL; g_tex2_w = g_tex2_h = 0; g_win2_gl = 0;
    guest_view_set_head2(FALSE);
}

static void win2_update(void)
{
    if (!g_win2_tried) {
        g_win2_tried = 1;
        const setup_cfg_t *cfg = setup_cfg_get();
        const char *e = getenv("DUAL_WINDOW");
        if (!cfg || !devcfg_video2_present(&cfg->devs) || (e && e[0] == '0')) return;
        /* prun's headless SDL (dummy driver) has no second screen to show — it keeps
         * the switch, and SHOT_SRC=c1 stays card 1's only reader. */
        const char *drv = SDL_GetCurrentVideoDriver();
        if (drv && !strcmp(drv, "dummy")) return;
        int w = 0, h = 0;
        SDL_GetWindowSize(g_win, &w, &h);
        /* On the host's other monitor when it has one; else wherever the window
         * manager puts it. */
        int di = SDL_GetWindowDisplayIndex(g_win), other = -1;
        for (int i = 0; i < SDL_GetNumVideoDisplays() && other < 0; i++) if (i != di) other = i;
        int pos = other >= 0 ? (int)SDL_WINDOWPOS_CENTERED_DISPLAY(other) : (int)SDL_WINDOWPOS_UNDEFINED;
        g_win2_gl = g_glctx != NULL;
        g_win2 = SDL_CreateWindow("OS Adapter — guest Monitor-2 (Video Card 2)",
                                  pos, pos, w, h, SDL_WINDOW_SHOWN | (g_win2_gl ? SDL_WINDOW_OPENGL : 0));
        if (g_win2 && g_win2_gl && SDL_GL_MakeCurrent(g_win2, g_glctx) != 0) {
            printf("[sdl] Monitor-2 window: no GL on it (%s) — software renderer\n", SDL_GetError());
            SDL_DestroyWindow(g_win2);
            g_win2_gl = 0;
            g_win2 = SDL_CreateWindow("OS Adapter — guest Monitor-2 (Video Card 2)",
                                      pos, pos, w, h, SDL_WINDOW_SHOWN);
        }
#ifndef _WIN32
        if (g_win2) win_icon(g_win2);
#endif
        if (g_win2 && g_win2_gl) SDL_GL_MakeCurrent(g_win, NULL);
        if (g_win2 && !g_win2_gl) g_ren2 = SDL_CreateRenderer(g_win2, -1, SDL_RENDERER_SOFTWARE);
        if (!g_win2 || (!g_win2_gl && !g_ren2)) {
            printf("[sdl] no Monitor-2 window (%s) — Switch Guest Monitor hotkey instead\n", SDL_GetError());
            win2_close();
            return;
        }
        guest_view_set_head2(TRUE);
        serial_printf("[sdl] guest Monitor-2 (video card 2): its own window %ux%u (%a)\n", (UINT64)w, (UINT64)h,
                      g_win2_gl ? "GPU postfx" : "software renderer, scaling only");
        SDL_RaiseWindow(g_win);                  /* keyboard focus stays on the main window */
    }
    if (!g_win2) return;
    const setup_cfg_t *cfg = setup_cfg_get();
    const guest_monitor_cfg_t *m = &cfg->mon[CARD_MON_IDX(*cfg, 1)];
    UINT64 pol = (UINT64)m->stretch_mode | (UINT64)m->scale_cap << 8 | (UINT64)m->aa_enabled << 16
               | (UINT64)m->crt_enabled << 24 | (UINT64)m->crt_scanline << 32 | (UINT64)m->crt_mask << 40
               | 1ull << 63;
    UINT32 seq = c1_guest_present_seq();
    if (!seq || (seq == g_win2_seq && pol == g_win2_pol)) return;
    surface_t f = c1_guest_present_current();
    g_win2_seq = seq;
    g_win2_pol = pol;
    UINT32 uw = f.used.w, uh = f.used.h;
    if (f.pixels && uw && uh && g_win2_gl) {
        int ww = 0, wh = 0;
        SDL_GL_GetDrawableSize(g_win2, &ww, &wh);
        SDL_GL_MakeCurrent(g_win2, g_glctx);
        gl_postfx_set_policy_head(1, m->stretch_mode, m->scale_cap, m->aa_enabled,
                                  m->crt_enabled, m->crt_scanline, m->crt_mask);
        gl_postfx_draw_head(1, &f, (UINT32)ww, (UINT32)wh);
        SDL_GL_SwapWindow(g_win2);
        SDL_GL_MakeCurrent(g_win, NULL);   /* the main frame binds its own window again */
    } else if (f.pixels && uw && uh) {
        if (uw != g_tex2_w || uh != g_tex2_h) {
            if (g_tex2) SDL_DestroyTexture(g_tex2);
            g_tex2 = SDL_CreateTexture(g_ren2, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING,
                                       (int)uw, (int)uh);
            g_tex2_w = uw; g_tex2_h = uh;
        }
        if (g_tex2) {
            SDL_UpdateTexture(g_tex2, NULL, f.pixels, (int)(f.stride * 4));
            int ww = 0, wh = 0;
            SDL_GetWindowSize(g_win2, &ww, &wh);
            UINT32 ox, oy, dw, dh;
            scale_geom_dst_rect(m->stretch_mode, m->scale_cap, uw, uh, (UINT32)ww, (UINT32)wh,
                                &ox, &oy, &dw, &dh);
            SDL_Rect dst = { (int)ox, (int)oy, (int)dw, (int)dh };
            SDL_SetRenderDrawColor(g_ren2, 0, 0, 0, 255);
            SDL_RenderClear(g_ren2);
            SDL_RenderCopy(g_ren2, g_tex2, NULL, &dst);
            SDL_RenderPresent(g_ren2);
        }
    }
    c1_guest_present_release();
}


void fb_flush(void)
{
    if (!fb.initialized) return;

    UINT64 t0 = tsc_rdtsc(), t1;
    fb_flush_drain_us = fb_flush_copy_us = fb_flush_submit_us = 0;
    fb_flush_copy_bytes = 0;

    if (g_glctx) {
        /* GPU 경로: present 가 이미 gl_postfx_draw 로 default framebuffer
         * 에 다 그렸다 — 여기서는 내보내기만.  CPU backbuffer 는 이 경로
         * 에서 쓰이지 않는다. */
        SDL_GL_SwapWindow(g_win);
        fb_flush_copy_us = tsc_to_us(tsc_rdtsc() - t0);   /* swap 비용 (복사 아님) */
    } else if (g_tex) {
        SDL_UpdateTexture(g_tex, NULL, fb.backbuf, (int)(fb.width * 4));
        t1 = tsc_rdtsc();
        fb_flush_copy_us    = tsc_to_us(t1 - t0);
        fb_flush_copy_bytes = (UINT64)fb.width * fb.height * 4u;
        SDL_RenderClear(g_ren);
        SDL_RenderCopy(g_ren, g_tex, NULL, NULL);
        SDL_RenderPresent(g_ren);
        fb_flush_submit_us = tsc_to_us(tsc_rdtsc() - t1);
    }

    fb_pump_events();
}

/* §kbd-grab — the keyboard goes with the mouse (2026-12-19 user: «the host cursor is out» must mean the keyboard is the
 * desktop's too).  The desktop takes its shortcuts before an ordinary window sees them (Xfce: Ctrl+F1..F12 = workspaces ·
 * GNOME: Super · Alt+Tab · Alt+F4), so a guest that uses them — DX-Ball's music keys are Ctrl+F* — needs the grab: a click
 * in the window (or the Release Mouse / Key Grab hotkey, default Ctrl+Alt+G) takes mouse and keyboard, the hotkey or losing
 * focus gives both back (mcap_set).  Until then plain keys still reach the guest; only the desktop's own shortcuts do not.
 * Before 12-19 the grab was on whenever the window had focus, and the hotkey had to be pressed twice to drop it.
 * MOUSE_CAPTURE=0 (no capture to go with) keeps that: on while focused, the hotkey toggles.  KBD_GRAB=0 never grabs. */
static BOOLEAN g_kgrab_user_off;         /* MOUSE_CAPTURE=0 only: released with the hotkey until toggled back */
static BOOLEAN g_kgrab_on;               /* last applied keyboard grab */
static BOOLEAN g_mcap;                   /* §mouse-capture — the mouse is ours */
static int     g_mrel_req;               /* the hotkey fired (input thread) — fb_pump_events acts on the window thread */
static int     g_mdrop_req;              /* §usb-allow — a password window of the desktop is about to open: let go of both, any thread */
void fb_drop_capture(void) { __atomic_store_n(&g_mdrop_req, 1, __ATOMIC_RELEASE); }
void fb_request_mouse_release(void) { __atomic_store_n(&g_mrel_req, 1, __ATOMIC_RELEASE); }
/* the chord the hotkey has now (the user may have rebound or unbound it) */
static const char *mrel_chord(void)
{
    static char s[HOTKEY_STR_MAX];
    hotkey_binding_t b = setup_cfg_hotkey(setup_cfg_get(), HOTKEY_ACTION_MOUSE_RELEASE);
    if (!b.key) return NULL;
    hotkey_format_display(&b, s, sizeof s);
    return s;
}
static void title_apply(void)
{
    if (!g_win) return;
    if (remote_mgr()) { SDL_SetWindowTitle(g_win, win_title()); return; }   /* §remote — a desktop app */
    const char *ch = mrel_chord();
    char t[320];
    if (remote_on()) {                     /* §box — a machine in a window on the user's desktop */
        if (!g_mcap)  snprintf(t, sizeof t, "%s  (click to capture the mouse and keyboard)", win_title());
        else if (ch)  snprintf(t, sizeof t, "%s  (mouse and keyboard captured - %s releases)", win_title(), ch);
        else          snprintf(t, sizeof t, "%s  (mouse and keyboard captured - no hotkey is bound to release them)", win_title());
        SDL_SetWindowTitle(g_win, t);
        return;
    }
    const char *k = ch ? ch : "(핫키 없음)";
    if (g_mcap)          snprintf(t, sizeof t, "OS Adapter (KVM dev-box) — 마우스 · 키보드 캡처됨 · %s 해제", k);
    else if (g_kgrab_on) snprintf(t, sizeof t, "OS Adapter (KVM dev-box) — 키보드 독점 · 클릭 = 마우스 캡처 · %s 키보드 해제", k);
    else                 snprintf(t, sizeof t, "OS Adapter (KVM dev-box) — 클릭 또는 %s = 마우스 · 키보드 캡처", k);
    SDL_SetWindowTitle(g_win, t);
}
static BOOLEAN mcap_enabled(void);
void host_end(const char *why);                      /* host/reset.c */
/* §host-end — the X server (Xwayland) went away: a logout.  libX11's own handler calls exit() on the thread that noticed,
 * holding the display's lock; the event pump and the presenter both notice, and the two exits waited for each other for
 * good — the process stayed with the disk images locked, and the machine's next start found its C: «in use».  Ours ends
 * the run without the exit handlers and never returns. */
#ifndef _WIN32
static int x_gone(Display *d) { (void)d; host_end("the desktop's display is gone"); return 0; }
static void x_gone_watch(void)
{
    const char *drv = SDL_GetCurrentVideoDriver();
    if (!drv || strcmp(drv, "x11")) return;
    void *x = dlopen("libX11.so.6", RTLD_NOW | RTLD_LOCAL);          /* the copy SDL has loaded */
    XIOErrorHandler (*set)(XIOErrorHandler) = x ? (XIOErrorHandler (*)(XIOErrorHandler))dlsym(x, "XSetIOErrorHandler") : NULL;
    if (set) set(x_gone);
}
#else
static void x_gone_watch(void) { }
#endif
/* §xwl-grab (2026-12-19) — an X11 window on a Wayland desktop (Xwayland): GNOME honours its keyboard grab only when the
 * window asked with this message (or is on GNOME's own list: gnome-boxes · virt-viewer …), else Super / Alt+Tab stay the
 * desktop's while we believe we hold them.  SDL does not send it.  Asked at each grab — the window is managed by then. */
static void xwl_grab_ask(void)
{
#ifndef _WIN32
    const char *drv = SDL_GetCurrentVideoDriver();
    if (!getenv("WAYLAND_DISPLAY") || !drv || strcmp(drv, "x11")) return;
    SDL_SysWMinfo wm;
    SDL_VERSION(&wm.version);
    if (!SDL_GetWindowWMInfo(g_win, &wm) || wm.subsystem != SDL_SYSWM_X11) return;
    static Atom (*xatom)(Display *, const char *, Bool);
    static Status (*xsend)(Display *, Window, Bool, long, XEvent *);
    static int (*xflush)(Display *);
    if (!xsend) {
        void *x = dlopen("libX11.so.6", RTLD_NOW | RTLD_LOCAL);
        if (!x) return;
        xatom  = (Atom (*)(Display *, const char *, Bool))dlsym(x, "XInternAtom");
        xflush = (int (*)(Display *))dlsym(x, "XFlush");
        xsend  = (Status (*)(Display *, Window, Bool, long, XEvent *))dlsym(x, "XSendEvent");
        if (!xatom || !xflush || !xsend) { xsend = NULL; return; }
    }
    XEvent e;
    memset(&e, 0, sizeof e);
    e.xclient.type = ClientMessage;
    e.xclient.window = wm.info.x11.window;
    e.xclient.message_type = xatom(wm.info.x11.display, "_XWAYLAND_MAY_GRAB_KEYBOARD", False);
    e.xclient.format = 32;
    e.xclient.data.l[0] = 1;
    xsend(wm.info.x11.display, DefaultRootWindow(wm.info.x11.display), False, SubstructureRedirectMask | SubstructureNotifyMask, &e);
    xflush(wm.info.x11.display);
    printf("[sdl] §xwl-grab: asked the Wayland desktop to honour this X11 window's keyboard grab\n");
#endif
}
static void kgrab_apply(void)
{
    static int on = -1;
    if (!g_win) return;
    if (on < 0) { const char *e = getenv("KBD_GRAB"); on = !(e && *e == '0') && !remote_mgr(); }   /* §remote: the desktop keeps its keys */
    BOOLEAN want = on && (mcap_enabled() ? g_mcap : !g_kgrab_user_off);
    if (want) xwl_grab_ask();
    SDL_SetWindowKeyboardGrab(g_win, want ? SDL_TRUE : SDL_FALSE);
#ifdef _WIN32
    /* SDL turns Alt+F4 into «close the window» itself, grab or not (no window manager to withhold it as on X11) — the
     * guest's Alt+F4 would end the machine.  Not grabbed: the desktop's meaning, as before. */
    SDL_SetHint(SDL_HINT_WINDOWS_NO_CLOSE_ON_ALT_F4, want ? "1" : "0");
#endif
    g_kgrab_on = want;
    title_apply();
    printf("[sdl] keyboard grab %s\n", want ? "on (while focused)" : "off");
    fflush(stdout);
}

/* §mouse-capture — a click in the window takes the mouse: the host cursor goes
 * away and the pointer is held inside (SDL relative mode), so the only wall is
 * the guest's own screen edge.  Uncaptured, the guest moved only as far as the
 * host pointer could: at the host screen's edge (or leaving the window) the guest
 * cursor stopped too — two walls to mind.  The Release Mouse hotkey releases (and takes it
 * back when it is out); so does losing focus.  The keyboard grab goes with it (§kbd-grab).  The
 * capturing click is not the guest's.  MOUSE_CAPTURE=0 never captures. */
static void mcap_set(BOOLEAN on)
{
    if (on == g_mcap || !g_win) return;
    if (SDL_SetRelativeMouseMode(on ? SDL_TRUE : SDL_FALSE) != 0) {
        printf("[sdl] §mouse-capture: relative mode refused (%s)\n", SDL_GetError());
        return;
    }
    g_mcap = on;
    extern void sdl_input_set_captured(BOOLEAN on);
    sdl_input_set_captured(on);
    kgrab_apply();                                   /* §kbd-grab — the keyboard goes with it (and the title) */
    printf("[sdl] mouse %s\n", on ? "captured (the Release Mouse hotkey releases)" : "released");
    fflush(stdout);
}
static BOOLEAN mcap_enabled(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("MOUSE_CAPTURE"); on = !(e && *e == '0') && !remote_mgr(); }   /* §remote: the host cursor stays */
    return on;
}

/* Drain the window's event queue WITHOUT drawing.  Kept separate from fb_flush
 * because the presenter may legitimately skip a submit (nothing new to show) —
 * and if the pump only ran as a side effect of drawing, a static screen would
 * stop accepting input and even the window's close button would stop working
 * (observed: Setup UI took one key, then froze until SIGKILL).  Input liveness
 * must not depend on there being a new frame. */
void fb_pump_events(void)
{
    if (!fb.initialized) return;
    if (__atomic_exchange_n(&g_mrel_req, 0, __ATOMIC_ACQ_REL)) {   /* the Release Mouse / Keyboard Grab hotkey */
        if (mcap_enabled()) mcap_set(!g_mcap);       /* §mouse-capture — mouse and keyboard together */
        else { g_kgrab_user_off = !g_kgrab_user_off; kgrab_apply(); }   /* §kbd-grab toggle */
    }
    if (__atomic_exchange_n(&g_mdrop_req, 0, __ATOMIC_ACQ_REL)) {
        if (mcap_enabled()) mcap_set(FALSE);
        else if (!g_kgrab_user_off) { g_kgrab_user_off = TRUE; kgrab_apply(); }
    }
    if (__atomic_exchange_n(&g_fs_req, 0, __ATOMIC_ACQ_REL) && remote_on()) {   /* §win-size — the Full Screen hotkey */
        BOOLEAN fs = (SDL_GetWindowFlags(g_win) & SDL_WINDOW_FULLSCREEN) != 0;
        SDL_SetWindowFullscreen(g_win, fs ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
        if (fs) g_fol_w = g_fol_h = 0;               /* back in a window: Follow Guest fits it again */
        printf("[sdl] §win-size full screen %s\n", fs ? "off" : "on");
        fflush(stdout);
    }
    follow_apply();
    seat_note_button();
    switch (runreg_take_request()) {                 /* §multi — the Manager asks: come to the front · turn off */
    case RUN_REQ_SHOW:
        if (SDL_GetWindowFlags(g_win) & SDL_WINDOW_MINIMIZED) SDL_RestoreWindow(g_win);
        SDL_RaiseWindow(g_win);
        break;
    case RUN_REQ_OFF: host_end("turned off from the Manager"); break;
    case RUN_REQ_BUTTON: seat_power_button(); break;
    default: break;
    }
    SDL_Event ev;
    /* PUMP_SLOW — the 2026-11-26 Windows run spent 0.6–8 s at a time in here (flush=… with swap ≈0.3 ms): the gap
     * between two returns of SDL_PollEvent (= the previous event's handling + this poll) over 30 ms is printed with the
     * previous event, so a blocking handler and a blocking poll (a Windows modal loop) tell apart.  Always on (rare). */
    UINT64 pm = tsc_rdtsc(); UINT32 pt = 0; INT32 pk = 0;
    for (;;) {
        UINT64 q0 = tsc_rdtsc();
        int got = SDL_PollEvent(&ev);
        { UINT64 qd = tsc_to_us(tsc_rdtsc() - q0); if (qd > 10000) fprintf(stderr, "[pump-slow]   SDL_PollEvent %llu ms\n", (unsigned long long)(qd / 1000)); }
        UINT64 pn = tsc_rdtsc(), pd = tsc_to_us(pn - pm);
        if (pd > 30000) { fprintf(stderr, "[pump-slow] %llu ms — after event 0x%x key %d (then the poll%s)\n",
                                  (unsigned long long)(pd / 1000), pt, pk, got ? "" : ", queue empty"); }
        if (!got) break;
        pm = pn; pt = ev.type; pk = (ev.type == SDL_KEYDOWN || ev.type == SDL_KEYUP) ? (INT32)ev.key.keysym.scancode : (ev.type == SDL_WINDOWEVENT ? 1000 + ev.window.event : -1);
        if (g_win2 && ev.type == SDL_WINDOWEVENT && ev.window.event == SDL_WINDOWEVENT_CLOSE &&
            ev.window.windowID == SDL_GetWindowID(g_win2)) {
            printf("[sdl] Monitor-2 window closed — Switch Guest Monitor hotkey from here on\n");
            fflush(stdout);
            win2_close();
            continue;
        }
        if (ev.type == SDL_QUIT ||
            (ev.type == SDL_WINDOWEVENT && ev.window.event == SDL_WINDOWEVENT_CLOSE)) {
            host_end("window closed");                                          /* reset.c §host-end */
        }
        /* §mouse-capture — the click that takes the mouse, and its release, stay ours */
        {
            static UINT8 swallow_up;
            if (ev.type == SDL_MOUSEBUTTONDOWN && !g_mcap && mcap_enabled()) {
                mcap_set(TRUE);
                if (g_mcap) { swallow_up = ev.button.button; continue; }
            }
            if (ev.type == SDL_MOUSEBUTTONUP && swallow_up && ev.button.button == swallow_up) {
                swallow_up = 0;
                continue;
            }
        }
        if (ev.type == SDL_WINDOWEVENT && ev.window.event == SDL_WINDOWEVENT_FOCUS_LOST)
            mcap_set(FALSE);
        if (ev.type == SDL_WINDOWEVENT && (ev.window.event == SDL_WINDOWEVENT_FOCUS_LOST || ev.window.event == SDL_WINDOWEVENT_FOCUS_GAINED)) {
            runreg_focus(ev.window.event == SDL_WINDOWEVENT_FOCUS_GAINED);          /* §multi-cores — the machine the user works with */
            host_pin_nudge();
        }
        if (ev.type == SDL_WINDOWEVENT && ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED &&
            ev.window.windowID == SDL_GetWindowID(g_win)) {
            win_resized();
            continue;
        }
        {   UINT64 h0 = tsc_rdtsc();
            sdl_input_handle_event(&ev);
            UINT64 hd = tsc_to_us(tsc_rdtsc() - h0);
            if (hd > 10000) fprintf(stderr, "[pump-slow]   handler %llu ms (event 0x%x)\n", (unsigned long long)(hd / 1000), ev.type);
        }
    }
}

/* present.c's weak seam — the GL context must follow whichever thread is
 * presenting.  present_frame runs on the main thread during the pre-run-loop
 * POST phase (present_now, worker gated out) and on the present worker after
 * that; an SDL_GLContext, like an EGL one, is current to at most one thread.
 *
 * The DRM tier had this fixed when the appliance's POST screen sat frozen with
 * eglSwapBuffers returning EGL_BAD_SURFACE.  The same defect was left here,
 * where it is quieter: SDL_GL_SwapWindow just fails silently, so the POST
 * frames were dropped with no error -- which is exactly the CPU/GPU mismatch
 * POSTFX_VERIFY reported at frames 2-5 on `make new` / prun and never on
 * bare metal. */
/* present.c — every presenter poke, under its `presenting` guard (no main frame
 * holds the context meanwhile). */
void host_display_head2_tick(void)
{
    if (fb.initialized) win2_update();
}

void host_display_gl_bind(void)
{
    if (g_glctx) SDL_GL_MakeCurrent(g_win, g_glctx);
}

void host_display_gl_unbind(void)
{
    if (g_glctx) SDL_GL_MakeCurrent(g_win, NULL);
}

/* One-shot host-display geometry dump (SDL dev-box variant of the DRM one) —
 * the window size the guest frame is scaled into.  Logged from the console
 * `shot` command; backend-neutral fb.* is dumped by vga_geom_dump. */
void host_display_dump_geometry(const char *when)
{
    UINT32 ww, wh;
    win_size(&ww, &wh);
    serial_printf("[geom] E-sdl %s win=%ux%u tex=%u gl=%u init=%u\n",
                  when ? when : "", (UINT64)ww, (UINT64)wh,
                  (UINT64)(g_tex != 0), (UINT64)(g_glctx != 0),
                  (UINT64)fb.initialized);
}

/* Lazy first-call bring-up.  Runs on the present worker thread (see file head).
 * Idempotent; on failure leaves fb.initialized == 0 (headless fallback). */
/* Dev-box SDL has a single window (no firmware-fb→GPU handoff like the appliance
 * host_drm); the POST→guest promotion is a no-op here. */
void host_display_promote(void) {}
unsigned char host_vol_ours(void) { return 0; }   /* config/host_cfg.h §host-vol — a window: the desktop's volume does it */
void host_display_carry(void) {}                              /* §screen-keep: the desktop places the window */
/* No firmware-framebuffer splash phase in the SDL dev-box (the window comes up
 * directly) — the splash is appliance/efifb-only. */
int  host_display_in_splash(void) { return 0; }
void host_display_splash_tick(void) {}
int  host_display_settled(void) { return fb.initialized; }   /* up = settled (no splash phase) */
int  host_display_promoted(void) { return 1; }               /* no renderer promotion here */
/* No GPU-accelerated renderer on the dev box either, so the POST leaves the
 * graphics-acceleration line off its checklist here as well.  It was always
 * vacuous in this build: promoted() above returns 1 before anything ran. */
int  host_display_accel_enabled(void) { return 0; }

void host_display_ensure(void)
{
    if (g_tried) return;
    g_tried = 1;

    UINT32 w, h;

#ifndef _WIN32
    /* X11 first, Wayland when there is no X (2026-12-19 user: not left to each PC's SDL — its default order differs by
     * build).  X11 is the path the window is made for: §mouse-raw is XInput2, GNOME draws its title bar.  An
     * SDL_VIDEODRIVER in the environment wins (SDL's own rule); neither there = SDL's other drivers, as before. */
    SDL_SetHint(SDL_HINT_VIDEODRIVER, "x11,wayland");
    if (SDL_Init(SDL_INIT_VIDEO) != 0) SDL_SetHint(SDL_HINT_VIDEODRIVER, NULL);
#else
    /* §win-dpi — our pixels are the screen's: without this Windows stretches the finished window on a 125 · 150 % display
     * (blurred, and «guest × whole scale» is no longer whole).  Sizes stay in pixels (no SDL point scaling). */
    SDL_SetHint(SDL_HINT_WINDOWS_DPI_AWARENESS, "permonitorv2");
    SDL_SetHint(SDL_HINT_WINDOWS_DPI_SCALING, "0");
#endif
    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        printf("[sdl] SDL_Init failed (%s) — running headless, no window\n", SDL_GetError());
        return;
    }
    printf("[sdl] video driver: %s\n", SDL_GetCurrentVideoDriver());
    x_gone_watch();
    remote_size();
    win_size(&w, &h);
#ifndef _WIN32
    /* §v3d-x11 — a machine with the virtio-gpu 3D option: on X11 the GL context through EGL, not SDL's default GLX —
     * the guest GPU's scanout is imported as a dma-buf only into an EGL context (host/gl_dmabuf.c).  Only those
     * machines (the rest keep GLX as they were) · an SDL_VIDEO_X11_FORCE_EGL in the environment wins · EGL failing
     * = GLX again below. */
    BOOLEAN egl_forced = FALSE;
    {
        const setup_cfg_t *sc = setup_cfg_get();
        const char *drv = SDL_GetCurrentVideoDriver();
        if (sc && devcfg_video_3d(&sc->devs) == 1 && drv && !strcmp(drv, "x11") && !getenv("SDL_VIDEO_X11_FORCE_EGL")) {
            SDL_SetHint(SDL_HINT_VIDEO_X11_FORCE_EGL, "1");
            egl_forced = TRUE;
            printf("[sdl] virtio-gpu 3D: the GL context through EGL (X11)\n");
        }
    }
gl_again:
#endif
    /* GPU postfx 를 먼저 시도한다 (§5.4 "확대/AA/CRT 의 GPU offload").
     * ES 3.0 컨텍스트가 서면 확대/AA/CRT 가 fragment shader 로 가고, CPU
     * 는 합성까지만 한다.  어느 단계든 실패하면 창을 지우고 아래의 기존
     * SDL_Renderer + CPU postfx 경로로 되돌아간다 — GPU 경로는 최적화지
     * 필수 경로가 아니다 (드라이버 없는 머신, 소프트웨어 GL 이 CPU 보다
     * 느린 머신).  POSTFX_GL=0 으로 강제로 CPU 경로를 쓸 수 있다 —
     * 두 경로를 나란히 놓고 화면을 대조할 때 필요하다. */
    if (postfx_gl_mode() != POSTFX_GL_OFF) {
#ifdef _WIN32
        /* §win-gles: a desktop GL context that runs the ES 3.0 shaders as they are (GL_ARB_ES3_compatibility — checked
         * after the load).  Windows drivers that give no GLES context of their own (AMD: no
         * WGL_EXT_create_context_es2_profile, measured 2026-11-26) still have this; SDL's ES route there is EGL = ANGLE. */
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
#else
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
#endif
        g_win = SDL_CreateWindow(win_title(),
                                 SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                 (int)w, (int)h,
                                 SDL_WINDOW_SHOWN | SDL_WINDOW_OPENGL | win_resizable());
        if (g_win) {
            g_glctx = SDL_GL_CreateContext(g_win);
            if (g_glctx) {
                SDL_GL_MakeCurrent(g_win, g_glctx);
                /* vsync off.  ★근거로 적혀 있던 문장 —「페이싱은 present_tick 이
                 * 게스트 vretrace 에 맞춰 이미 하고 있다 (present_set_vtotal)」—
                 * 은 더 이상 참이 아니다.  present_set_vtotal 은 667c9107 이후
                 * no-op 이라 이 축에는 페이서가 아무도 없다.
                 *
                 * 그래도 켜지 않는 이유는 따로 있다: 1 로 두면 스왑이 블록해 present
                 * 워커를 프레임 대부분 세우는데, 그게 2026-07-22 에 실기에서 재고
                 * 걷어낸 그 대기다 (drain 15.7 ms / 16.8 ms).  이 축의 올바른 답은
                 * vsync 가 아니라 시간 바닥이다 —
                 * DESIGN-LINUX-KVM-PIVOT.md §5.4.1 (3번: 신호 없는 축). */
                SDL_GL_SetSwapInterval(0);
#ifdef _WIN32
                extern int osa_gles_load(void);              /* §win-gles: the driver's functions (no GLES library) */
                BOOLEAN es3 = SDL_GL_ExtensionSupported("GL_ARB_ES3_compatibility");
                if (!es3) printf("[sdl] the GL driver cannot run ES 3.0 shaders (no GL_ARB_ES3_compatibility)\n");
                if (es3 && osa_gles_load() == 0 && gl_postfx_init()) {
#else
                if (gl_postfx_init()) {
#endif
                    /* ★만든 것과 «합성기에 공개하는 것» 이 갈라져 있다
                     * (render/gl_postfx.h).  DRM 축은 준비를 워커에서 하고
                     * 공개는 스캔아웃 전환과 같은 구간에서 하기 때문인데,
                     * 이 축은 둘이 같은 자리라 바로 공개한다 — 안 부르면
                     * GPU 경로를 세워 놓고 CPU 로 그리게 된다. */
                    gl_postfx_publish();
                    /* §gl-handoff — let go of the context here: every present binds it for its frame and lets go after
                     * the flush (present.c host_display_gl_bind/unbind).  This runs on the present WORKER, and when the
                     * main thread paused that worker before its first frame (POST: present_pause_worker — the window
                     * took 346 ms) the worker kept the context: the main thread's bind failed, and GL with no current
                     * context answers every glGetError with GL_INVALID_OPERATION — gl_postfx.c's «drain the old errors»
                     * loop never ended (11-27, Windows wnew: POST frozen at Memory Test 0K, one thread at 100 %). */
                    SDL_GL_MakeCurrent(g_win, NULL);
                } else {
                    SDL_GL_DeleteContext(g_glctx);
                    g_glctx = NULL;
                    gl_postfx_retract();
                }
            }
            if (!g_glctx) {
                printf("[sdl] no ES3 context (%s) — CPU postfx\n", SDL_GetError());
                SDL_DestroyWindow(g_win);
                g_win = NULL;
            }
        } else printf("[sdl] no GL window (%s) — CPU postfx\n", SDL_GetError());
#ifndef _WIN32
        if (!g_win && egl_forced) {                       /* §v3d-x11 — no EGL here: GLX as before */
            printf("[sdl] EGL on X11 failed — GLX\n");
            egl_forced = FALSE;
            SDL_SetHint(SDL_HINT_VIDEO_X11_FORCE_EGL, "0");
            SDL_GL_UnloadLibrary();
            goto gl_again;
        }
#endif
    }

    if (!g_win) {
        g_win = SDL_CreateWindow(win_title(),
                                 SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                 (int)w, (int)h, SDL_WINDOW_SHOWN | win_resizable());
    }
    if (!g_win) {
        printf("[sdl] CreateWindow failed (%s) — headless\n", SDL_GetError());
        return;
    }
#ifndef _WIN32
    win_icon(g_win);
#endif
    remote_keep_title();
    kgrab_apply();      /* §kbd-grab — off until the mouse is captured (title · log) */
#ifdef _WIN32
    /* Windows: a Manager ⇄ Setup swap is a new process (host/win/compat.c execv) — the one before allowed it the
     * foreground (AllowSetForegroundWindow); take it, or the keys keep going to whatever was behind */
    SDL_RaiseWindow(g_win);
    osa_win_ready();
#endif
    /* Disable IME/text-input composition.  We translate raw physical
     * scancodes (host/sdl_input.c uses keysym.scancode) and never consume
     * SDL_TEXTINPUT, but SDL2 leaves text input active by default — which on
     * a CJK host (e.g. a Korean ibus/fcitx desktop) makes the IME swallow
     * letter keys for Hangul composition, so the guest only ever sees the keys
     * the IME ignores (digits, Enter, arrows).  Stop it so every physical key
     * reaches the guest regardless of host input method. */
    SDL_StopTextInput();

    /* CPU 경로만 SDL_Renderer + 스트리밍 텍스처가 필요하다.  GPU 경로는
     * default framebuffer 에 직접 그리므로 둘 다 안 만든다 (같은 창에
     * GL 컨텍스트와 SDL_Renderer 를 겹쳐 두면 서로의 GL 상태를 밟는다). */
    if (!g_glctx) {
        g_ren = SDL_CreateRenderer(g_win, -1, SDL_RENDERER_ACCELERATED);
        if (!g_ren) g_ren = SDL_CreateRenderer(g_win, -1, 0);   /* software fallback */
        /* ★어느 것을 «받았는지» 를 찍는다.  ACCELERATED 를 «요청» 했다는 사실은
         * 아무것도 보장하지 않고(실패하면 조용히 소프트웨어로 떨어진다), 그 차이가
         * 설계 판단을 뒤집는다: 확대를 RenderCopy 에 맡기는 것이 이득인지 아닌지가
         * 여기서 갈린다 — accelerated 면 확대 쓰기가 GPU 쪽에서 일어나 큰 버퍼가
         * CPU↔텍스처 경계를 안 건너고, software 면 SDL 이 CPU 로 같은 픽셀을 써서
         * 이득이 없다(우리 확대기보다 나쁠 수도 있다). */
        if (g_ren) {
            SDL_RendererInfo ri;
            if (SDL_GetRendererInfo(g_ren, &ri) == 0)
                serial_printf("[sdl] renderer='%a' accel=%d software=%d vsync=%d "
                              "target_tex=%d max_tex=%dx%d\n",
                              ri.name ? ri.name : "?",
                              (UINT64)((ri.flags & SDL_RENDERER_ACCELERATED) != 0),
                              (UINT64)((ri.flags & SDL_RENDERER_SOFTWARE) != 0),
                              (UINT64)((ri.flags & SDL_RENDERER_PRESENTVSYNC) != 0),
                              (UINT64)((ri.flags & SDL_RENDERER_TARGETTEXTURE) != 0),
                              (UINT64)ri.max_texture_width, (UINT64)ri.max_texture_height);
        }
        if (!g_ren) {
            printf("[sdl] CreateRenderer failed (%s) — headless\n", SDL_GetError());
            return;
        }
        g_tex = SDL_CreateTexture(g_ren, SDL_PIXELFORMAT_ARGB8888,
                                  SDL_TEXTUREACCESS_STREAMING, (int)w, (int)h);
        if (!g_tex) {
            printf("[sdl] CreateTexture failed (%s) — headless\n", SDL_GetError());
            return;
        }
    }

    /* §5.4.1 — 이 축에는 vblank 신호가 없다 (fb_present_sink_state 를 override 하지
     * 않으므로 present.c 의 weak default = UNKNOWN 이 그대로 산다).  대신 바닥의
     * «값» 은 댈 수 있다: 실제 디스플레이의 refresh 를 묻는다.  60 을 상수로 박으면
     * 144 Hz 패널에서 조용히 저더가 생긴다.
     *
     * 한 번만 조회한다 — 창을 다른 모니터로 옮겨도 갱신되지 않는다.  창 생성과 같은
     * 수명이고, 갱신하려면 SDL_WINDOWEVENT_DISPLAY_CHANGED 를 따라다녀야 하는데 그
     * 값이 바닥에 주는 차이가 그 복잡도를 안 산다. */
    {
        SDL_DisplayMode dm; memset(&dm, 0, sizeof dm);
        int di = SDL_GetWindowDisplayIndex(g_win);
        if (di >= 0 && SDL_GetCurrentDisplayMode(di, &dm) == 0 && dm.refresh_rate > 0)
            g_display_period_us = 1000000ULL / (UINT64)dm.refresh_rate;
        serial_printf("[sdl] display refresh=%d Hz -> present period=%d us "
                      "(0 = 조회 실패 → present.c 가 60 Hz 로 폴백)\n",
                      (UINT64)(dm.refresh_rate > 0 ? dm.refresh_rate : 0),
                      (UINT64)g_display_period_us);
    }

    fb.backbuf        = calloc((size_t)w * h, sizeof(UINT32));
    if (!fb.backbuf) { printf("[sdl] backbuffer alloc failed — headless\n"); return; }
    fb.base           = NULL;          /* no MMIO base; SDL texture is the target */
    fb.width          = w;
    fb.height         = h;
    fb.pixels_per_line = w;
    fb.draw           = fb.backbuf;
    fb.draw_stride    = w;
    fb.swap_rb        = FALSE;

    /* postfx live policy must be set once before postfx_blit reads it — the
     * static CRT LUTs default to zero (would render black with crt on).  Dev
     * default: integer scale, auto cap, CRT off for an unmodified first light.
     * §sdl-policy — but this window comes up lazily (present.c host_display_ensure, at the first frame), AFTER
     * setup_cfg_init already pushed the machine's saved policy: the defaults here overwrote it, so Stretch Mode /
     * Anti-Aliasing / CRT Effect from SETUP.INI never reached the screen until Setup touched them (12-07 Windows
     * box runner: SETUP.INI fit + CRT on → 1x integer, no CRT).  Read SETUP.INI → its values; none → the defaults. */
    const setup_cfg_t *scfg = setup_cfg_get();
    if (scfg)
        postfx_set_display_policy(SHOWN_MON(*scfg).stretch_mode, SHOWN_MON(*scfg).scale_cap,
                                  SHOWN_MON(*scfg).aa_enabled, SHOWN_MON(*scfg).crt_enabled,
                                  SHOWN_MON(*scfg).crt_scanline, SHOWN_MON(*scfg).crt_mask);
    else
        postfx_set_display_policy(STRETCH_MODE_INTEGER, SCALE_CAP_AUTO,
                                  FALSE /*aa*/, FALSE /*crt*/,
                                  CRT_STRENGTH_OFF, CRT_STRENGTH_OFF);

    fb.initialized = TRUE;
    printf("[sdl] display online: %ux%u window (%s postfx)\n",
           w, h, g_glctx ? "GPU" : "CPU");
    fflush(stdout);
}

/* Bare-metal debug markers (DEBUG_BOOT_MARKERS) — irrelevant with a window.
 * boot_marker / boot_marker_hex / boot_marker_vmexit are stubbed in vmm_test.c. */
void boot_marker_hb(void) {}
void boot_marker_isr(void) {}
void boot_marker_alive(void) {}
