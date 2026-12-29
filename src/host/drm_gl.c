/*
 * drm_gl.c — GBM/EGL 스캔아웃 버퍼 + ES3 컨텍스트 (어플라이언스/베어메탈).
 *
 * dumb-buffer 경로는 "CPU 가 만든 프레임을 GPU 메모리로 memcpy 하고 그걸
 * 스캔아웃" 이다.  여기서는 GPU 가 스캔아웃할 버퍼에 GPU 가 직접 그린다 —
 * 복사가 사라지고, 확대/AA/CRT 가 fragment shader 로 간다.
 *
 * 프레임 한 장의 수명 (kmscube 와 같은 표준 GBM 흐름):
 *
 *   gl_postfx_draw()              셰이더가 EGL surface 의 back buffer 에 그림
 *   eglSwapBuffers()              back → front, GBM 이 새 bo 를 하나 내놓음
 *   gbm_surface_lock_front_buffer 그 bo 를 우리가 붙잡음 (GBM 이 재활용 못 함)
 *   drmModeAddFB2                 bo 를 KMS 가 아는 fb_id 로 등록 (bo 당 1 회,
 *                                 user_data 에 캐시 — 매 프레임 등록하면 커널
 *                                 객체가 계속 쌓인다)
 *   [drm.c] drmModePageFlip       vblank 에 스캔아웃 전환
 *   gbm_surface_release_buffer    flip 이 끝나 화면에서 내려온 *직전* bo 반납
 *
 * 마지막 순서가 중요하다: 지금 스캔아웃 중인 bo 를 반납하면 GBM 이 그걸
 * 다시 그리기 대상으로 내줘서 화면이 찢어진다.  그래서 bo 를 두 칸
 * (scanout / pending) 으로 들고, flip 완료 후에만 한 칸을 놓는다.
 */
#define _GNU_SOURCE
#include "host/drm_gl.h"
#include "render/gl_postfx.h"
#include "tools/serial.h"
#include "tools/tsc.h"   /* host_boot_stamp — per-step timing of this function */

#include <gbm.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>   /* DRM_FORMAT_MOD_INVALID */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <pthread.h>

static int              g_fd = -1;
static struct gbm_device  *g_gbm;
static struct gbm_surface *g_gs;
static EGLDisplay       g_dpy = EGL_NO_DISPLAY;
static EGLContext       g_ctx = EGL_NO_CONTEXT;
static EGLSurface       g_surf = EGL_NO_SURFACE;
static EGLConfig        g_cfg;      /* the surfaces' config — head 2's surface reuses it */

/* §dual-head — head 2: guest Monitor-2's own output (drm_gl.h). */
static struct gbm_surface *g_gs2;
static EGLSurface       g_surf2 = EGL_NO_SURFACE;
static uint32_t         g_w2, g_h2;
static struct gbm_bo   *g_bo2_scanout, *g_bo2_pending;

/* ★gl_postfx 와 같은 두 플래그 규약 (render/gl_postfx.h 참조).
 *   g_active = GBM/EGL/셰이더가 «세워져 있다» — 세운 스레드가 켠다.
 *   g_live   = 화면 경로가 «GL 로 넘어갔다» — 표시 스레드만 켠다.
 * fb_flush 가 drm_gl_active() 로 분기하므로(drm.c), 준비만 된 상태에서
 * 이게 참이면 표시 스레드가 아직 모드셋도 안 된 EGL 서피스에 swap 을 걸고
 * 그 bo 로 page-flip 을 시도한다.  두 플래그의 존재 이유가 그것이다. */
static int              g_active;
static int              g_live;
static uint32_t         g_w, g_h;   /* g_active 일 때 세워진 크기 */

/* 화면에 올라가 있는 bo 와, 방금 flip 을 건 bo. */
static struct gbm_bo   *g_bo_scanout;
static struct gbm_bo   *g_bo_pending;

/* bo 하나가 파괴될 때 그 fb_id 도 같이 지운다 (GBM 이 bo 를 버릴 때 호출). */
struct bo_fb { int fd; uint32_t fb_id; };

static void bo_fb_destroy(struct gbm_bo *bo, void *data)
{
    (void)bo;
    struct bo_fb *bf = data;
    if (!bf) return;
    if (bf->fb_id) drmModeRmFB(bf->fd, bf->fb_id);
    free(bf);
}

/* bo → DRM fb_id.  bo 마다 한 번만 등록하고 user_data 에 붙여 재사용한다. */
static uint32_t bo_to_fb_id(struct gbm_bo *bo)
{
    struct bo_fb *bf = gbm_bo_get_user_data(bo);
    if (bf) return bf->fb_id;

    uint32_t w = gbm_bo_get_width(bo);
    uint32_t h = gbm_bo_get_height(bo);
    uint32_t fmt = gbm_bo_get_format(bo);
    uint32_t fb_id = 0;

    uint32_t handles[4] = {0}, strides[4] = {0}, offsets[4] = {0};
    uint64_t mods[4] = {0};
    int planes = gbm_bo_get_plane_count(bo);
    if (planes < 1) planes = 1;
    if (planes > 4) planes = 4;
    uint64_t mod = gbm_bo_get_modifier(bo);
    for (int i = 0; i < planes; i++) {
        handles[i] = gbm_bo_get_handle_for_plane(bo, i).u32;
        strides[i] = gbm_bo_get_stride_for_plane(bo, i);
        offsets[i] = gbm_bo_get_offset(bo, i);
        mods[i]    = mod;
    }

    /* 최신 GPU 는 스캔아웃 버퍼가 타일링돼 있고 그 레이아웃이 modifier 로
     * 표현된다.  modifier 를 빼고 등록하면 커널이 linear 로 오해해 화면이
     * 깨지므로, 유효한 modifier 가 있으면 그걸 실어 등록한다. */
    if (mod != DRM_FORMAT_MOD_INVALID &&
        drmModeAddFB2WithModifiers(g_fd, w, h, fmt, handles, strides, offsets,
                                   mods, &fb_id, DRM_MODE_FB_MODIFIERS) == 0) {
        /* ok */
    } else if (drmModeAddFB2(g_fd, w, h, fmt, handles, strides, offsets,
                             &fb_id, 0) != 0) {
        /* 아주 오래된 커널/드라이버용 마지막 폴백. */
        if (drmModeAddFB(g_fd, w, h, 24, 32, strides[0], handles[0], &fb_id) != 0) {
            serial_printf("[drmgl] AddFB failed: %a\n", strerror(errno));
            return 0;
        }
    }

    bf = calloc(1, sizeof *bf);
    if (!bf) return fb_id;          /* 캐시만 실패 — 이번 프레임은 유효 */
    bf->fd = g_fd; bf->fb_id = fb_id;
    gbm_bo_set_user_data(bo, bf, bo_fb_destroy);
    return fb_id;
}

static void teardown(void)
{
    if (g_dpy != EGL_NO_DISPLAY) {
        eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (g_surf != EGL_NO_SURFACE) eglDestroySurface(g_dpy, g_surf);
        if (g_surf2 != EGL_NO_SURFACE) eglDestroySurface(g_dpy, g_surf2);
        if (g_ctx  != EGL_NO_CONTEXT) eglDestroyContext(g_dpy, g_ctx);
        eglTerminate(g_dpy);
    }
    g_dpy = EGL_NO_DISPLAY; g_ctx = EGL_NO_CONTEXT; g_surf = EGL_NO_SURFACE; g_surf2 = EGL_NO_SURFACE;
    if (g_gs2) { gbm_surface_destroy(g_gs2); g_gs2 = NULL; }
    g_bo2_scanout = g_bo2_pending = NULL; g_w2 = g_h2 = 0;
    if (g_gs)  { gbm_surface_destroy(g_gs); g_gs = NULL; }
    if (g_gbm) { gbm_device_destroy(g_gbm); g_gbm = NULL; }
    /* 셰이더/텍스처는 이 컨텍스트와 함께 죽었다.  gl_postfx 쪽 플래그를
     * 안 되돌리면 합성기가 죽은 컨텍스트로 계속 그리러 간다 — 모드셋 실패
     * 폴백에서 실제로 화면을 잃는 경로였다. */
    gl_postfx_retract();
    g_active = 0; g_live = 0; g_w = g_h = 0;
}

/* ★The GPU renderer is OPT-IN — but NOT for the reasons this comment used to
 * give.  Both of them have since been measured away, and what is left is a much
 * narrower one: there is no user-facing switch yet.
 *
 * The old rationale was (a) the CPU path drops almost nothing — 0.82% of ticks on
 * the worst workload measured (dev-box, AMD Raven Ridge, 2026-07-22: Doom 2 with
 * stretch + CRT + AA, compositing 14-17.5 ms against a 14.28 ms budget) — and
 * (b) enabling GL costs ~2 s of Mesa dlopen (~217 MB of gallium + LLVM off META),
 * so paying it by default buys frames nobody is dropping.
 *
 * ★(a) died on the APPLIANCE, which is the axis that decides (Vega 8, 1600x900,
 * kernel 6.12, 2026-08-19).  There one full-screen CPU postfx refresh is 15.4 ms
 * against a 16.65 ms display period — 92.5% of budget, over it by 245 us — and
 * the tick-skip rate is 57.3% with stretch + CRT + AA, against 0% with integer
 * scaling and AA/CRT off.  The 0.82% was not wrong; it was measured on a smaller
 * panel with a different display policy.  A number that names no axis is a number
 * about no machine.
 *
 * The GPU path closed it: postfx 15,408 -> 335 us (46x), present dur p50 1,241 us
 * = 7.5% of budget, zero overruns.  After that the display stopped being the
 * limiter at all — draw_dt sat at 27 ms (37 Hz) on the guest-side VBE dot clock,
 * which was then the only thing in the way.  That one is now fixed too (the
 * Cirrus VCLK PLL went unread, so every Cirrus mode ran on the crystal —
 * vga_regs.c §cirrus-vclk); draw_dt is 16.7 ms at 800x600.
 *
 * ★(b) died in this file: the Mesa dlopen no longer sits on the boot path.
 * drm_gl_prepare() hands it to a worker while the POST keeps drawing, so the cost
 * of enabling GL is no longer 2 s of frozen screen.
 *
 * ★기본값 ON (2026-08-20, 사용자 결정).  이 문단이 있던 자리에는 「켜는 것은
 * 표시 정책 결정인데 사용자가 기기에서 되돌릴 방법이 없다(Setup 항목 미구현)」는
 * 유보가 있었다.  그 유보의 두 발이 다 빠졌다:
 *
 *   · 되돌릴 방법 — GRUB 에서 `osaenv.POSTFX_GL=0` 로 기기에서 끌 수 있다.
 *     굽기 없이 부팅마다 고를 수 있는 스위치이고, 그게 이 유보가 요구하던 것이다
 *   · 켜는 비용 — Mesa dlopen 이 부팅 경로에서 빠졌다(drm_gl_prepare 워커).
 *     실기 검증에서 승격 대기 0 ms
 *
 * 반대편 근거는 위 문단들에 이미 실측으로 있다: 실기 1600x900 풀옵션에서 CPU
 * postfx 는 예산의 92.5% 를 쓰고 틱 스킵률이 57.3% 다.  ★그 측정이 GL 경로를
 * 다시 최적화하는 라운드를 시작하게 한 계기였다 — 즉 이 기본값은 그 라운드가
 * 끝난 뒤에 남은 마지막 한 걸음이다.
 *
 * Setup 항목이 생기면 이 기본값은 그 항목이 소유해야 한다(표시 정책이니).
 * 그때까지의 소유자가 여기다.
 *
 * 선택기는 POSTFX_GL (render/gl_postfx.h — SDL 축과 공통).  기본값이 뒤집혔으니
 * «켜는 스위치» 가 아니라 «고르는 스위치» 다. */
int drm_gl_enabled(void)
{
    return postfx_gl_mode() != POSTFX_GL_OFF;
}

/* GBM/EGL/셰이더를 세운다.  ★화면은 건드리지 않는다 — 모드셋도, page-flip
 * 도, 살아있는 fb 에 대한 AddFB 도 없다.  그래서 이 함수가 도는 동안 표시
 * 스레드는 dumb 버퍼로 계속 그릴 수 있고, 실제로 이 함수는 그러라고 워커
 * 스레드에서 돈다 (drm_gl_prepare).  화면 소유권이 넘어가는 것은 호출자가
 * 나중에 거는 drmModeSetCrtc 한 번뿐이다.
 *
 * 끝나면 컨텍스트를 «놓고» 리턴한다 — 배달받는 쪽이 다른 스레드다. */
static int gl_bringup(int drm_fd, uint32_t w, uint32_t h)
{
    serial_printf("[drmgl] GPU renderer on -- bringing up GBM/EGL\n");
    g_fd = drm_fd;

    host_boot_stamp("    gl: gbm_create_device");
    g_gbm = gbm_create_device(drm_fd);
    if (!g_gbm) { serial_printf("[drmgl] gbm_create_device failed\n"); return -1; }

    /* SCANOUT|RENDERING = KMS 가 스캔아웃할 수 있으면서 GL 이 그릴 수 있는
     * 버퍼.  포맷은 dumb 경로와 같은 XRGB8888 (fb_color_to_hw 가 항등인
     * 이유이기도 하다). */
    g_gs = gbm_surface_create(g_gbm, w, h, GBM_FORMAT_XRGB8888,
                              GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
    if (!g_gs) { serial_printf("[drmgl] gbm_surface_create %ux%u failed\n",
                               (UINT64)w, (UINT64)h); goto fail; }

    /* eglGetDisplay 대신 platform 확장을 쓴다 — GBM 을 native display 로
     * 넘기는 건 EGL_KHR_platform_gbm 의 계약이고, 구형 경로는 드라이버가
     * 추측에 의존한다. */
    PFNEGLGETPLATFORMDISPLAYEXTPROC get_pdpy =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    if (get_pdpy)
        g_dpy = get_pdpy(EGL_PLATFORM_GBM_KHR, g_gbm, NULL);
    else
        g_dpy = eglGetDisplay((EGLNativeDisplayType)g_gbm);
    if (g_dpy == EGL_NO_DISPLAY) { serial_printf("[drmgl] eglGetDisplay failed\n"); goto fail; }

    EGLint major = 0, minor = 0;
    host_boot_stamp("    gl: eglInitialize (Mesa driver load)");
    if (!eglInitialize(g_dpy, &major, &minor)) {
        serial_printf("[drmgl] eglInitialize failed (0x%x)\n", (UINT64)eglGetError());
        goto fail;
    }
    if (!eglBindAPI(EGL_OPENGL_ES_API)) { serial_printf("[drmgl] bindAPI failed\n"); goto fail; }

    const EGLint cfg_attr[] = {
        EGL_SURFACE_TYPE,    EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE,        8,
        EGL_GREEN_SIZE,      8,
        EGL_BLUE_SIZE,       8,
        EGL_ALPHA_SIZE,      0,
        EGL_NONE
    };
    /* config 는 여러 개가 매칭되는데, GBM surface 와 붙이려면 그 config 의
     * NATIVE_VISUAL_ID 가 surface 포맷과 같아야 한다 — 안 맞으면
     * eglCreateWindowSurface 가 BAD_MATCH 로 떨어지거나 색이 뒤바뀐다. */
    /* Ask how many match FIRST, then fetch them all.  A fixed 32-entry buffer
     * is not "plenty" -- it is a silent truncation, and on this GPU the answer
     * came back as exactly 32 with the XRGB8888 config somewhere past the cut,
     * which reads as "no such config" when it is really "did not look". */
    EGLint total = 0;
    host_boot_stamp("    gl: eglChooseConfig");
    if (!eglChooseConfig(g_dpy, cfg_attr, NULL, 0, &total) || total <= 0) {
        serial_printf("[drmgl] no ES3 EGLConfig\n");
        goto fail;
    }
    EGLConfig *cfgs = calloc((size_t)total, sizeof *cfgs);
    if (!cfgs) { serial_printf("[drmgl] EGLConfig alloc failed\n"); goto fail; }

    EGLConfig cfg = NULL;
    EGLint n = 0;
    if (eglChooseConfig(g_dpy, cfg_attr, cfgs, total, &n)) {
        for (EGLint i = 0; i < n; i++) {
            EGLint vid = 0;
            if (eglGetConfigAttrib(g_dpy, cfgs[i], EGL_NATIVE_VISUAL_ID, &vid) &&
                (uint32_t)vid == GBM_FORMAT_XRGB8888) { cfg = cfgs[i]; break; }
        }
    }
    if (!cfg) {
        /* Dump what WAS on offer, as fourcc, so the next run on hardware says
         * which format to match instead of costing another flash-and-boot. */
        serial_printf("[drmgl] no EGLConfig with XRGB8888 visual (%d of %d);"
                      " visuals offered:\n", (INT64)n, (INT64)total);
        for (EGLint i = 0; i < n && i < 16; i++) {
            EGLint vid = 0;
            if (!eglGetConfigAttrib(g_dpy, cfgs[i], EGL_NATIVE_VISUAL_ID, &vid))
                continue;
            char fc[5] = { (char)(vid & 0xFF), (char)((vid >> 8) & 0xFF),
                           (char)((vid >> 16) & 0xFF), (char)((vid >> 24) & 0xFF), 0 };
            serial_printf("[drmgl]   cfg[%d] visual=0x%x '%a'\n",
                          (INT64)i, (UINT64)(uint32_t)vid, fc);
        }
        free(cfgs);
        goto fail;
    }
    free(cfgs);

    const EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    host_boot_stamp("    gl: eglCreateContext");
    g_ctx = eglCreateContext(g_dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
    if (g_ctx == EGL_NO_CONTEXT) {
        serial_printf("[drmgl] eglCreateContext failed (0x%x)\n", (UINT64)eglGetError());
        goto fail;
    }

    PFNEGLCREATEPLATFORMWINDOWSURFACEEXTPROC mk_surf =
        (PFNEGLCREATEPLATFORMWINDOWSURFACEEXTPROC)
            eglGetProcAddress("eglCreatePlatformWindowSurfaceEXT");
    g_cfg = cfg;
    if (mk_surf)
        g_surf = mk_surf(g_dpy, cfg, g_gs, NULL);
    else
        g_surf = eglCreateWindowSurface(g_dpy, cfg, (EGLNativeWindowType)g_gs, NULL);
    if (g_surf == EGL_NO_SURFACE) {
        serial_printf("[drmgl] eglCreateWindowSurface failed (0x%x)\n",
                      (UINT64)eglGetError());
        goto fail;
    }

    if (!eglMakeCurrent(g_dpy, g_surf, g_surf, g_ctx)) {
        serial_printf("[drmgl] eglMakeCurrent failed (0x%x)\n", (UINT64)eglGetError());
        goto fail;
    }

    /* vsync 페이싱은 page-flip 이 한다 (drain_flip).  EGL 에도 맡기면 두
     * 군데서 블록해 프레임이 밀린다. */
    eglSwapInterval(g_dpy, 0);

    host_boot_stamp("    gl: gl_postfx_init (shader compile)");
    if (!gl_postfx_init()) {
        serial_printf("[drmgl] gl_postfx_init failed -- dumb-buffer + CPU postfx\n");
        goto fail;
    }

    g_active = 1;
    g_w = w; g_h = h;
    /* 컨텍스트를 놓는다.  EGL 컨텍스트는 한 번에 한 스레드만 current 이고,
     * 이걸 쓸 스레드는 표시 스레드다 (drm_gl_init 이 bind 한다). */
    eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    host_boot_stamp("    gl: init complete");   /* closes the last step above */
    serial_printf("[drmgl] GBM/EGL scanout online: %ux%u EGL %u.%u\n",
                  (UINT64)w, (UINT64)h, (UINT64)major, (UINT64)minor);
    return 0;

fail:
    teardown();
    return -1;
}

/* ---- 비동기 준비 -----------------------------------------------------
 *
 * 비싼 것은 gl_bringup 안의 두 단계다 — eglInitialize 가 Mesa 를 META 에서
 * dlopen 하는 2.22 s 와 셰이더 컴파일 0.52 s (실기 실측).  이걸 승격 시점에
 * 동기로 부르면 그 2.88 s 동안 표시 스레드가 present tick 안에 들어가 있어
 * POST 화면이 통째로 정지하고 입력도 안 드레인된다.
 *
 * 그래서 디스플레이를 «최종 장치로» 잡은 직후 워커에 던져 두고 (drm.c 의
 * host_display_ensure), POST 는 그동안 메모리 카운트업과 나머지 OK 를 계속
 * 그린다.  승격이 올 때쯤이면 대개 이미 끝나 있다.
 *
 * 상태 전이는 전부 표시 스레드에서만 읽고 쓴다 (host_display_ensure /
 * drm_promote_gl_in_place 는 같은 스레드다).  워커가 쓰는 것은 gl_bringup 이
 * 만지는 자원뿐이고, 그 가시성은 pthread_join 이 보장한다. */
static pthread_t g_prep_thread;
static int       g_prep_inflight;
static int       g_prep_fd;
static uint32_t  g_prep_w, g_prep_h;

/* 이 «스레드» 가 읽은 바이트.  /proc/thread-self/io 는 스레드별이라, 같은 시각에
 * 메인 스레드가 도는 디스크 열거와 섞이지 않는다 — process-wide 인 /proc/self/io
 * 를 쓰면 둘이 합쳐져 아무것도 못 가른다.
 *
 * rchar      = read(2)/페이지폴트로 «논리적으로» 읽은 양
 * read_bytes = 실제로 블록 계층에서 «디스크로부터» 읽은 양 (페이지 캐시 적중 제외)
 * 둘의 차이가 캐시 적중분이고, read_bytes 가 시간을 설명해야 할 값이다. */
static void prep_io_bytes(UINT64 *rchar, UINT64 *rbytes)
{
    *rchar = *rbytes = 0;
    FILE *f = fopen("/proc/thread-self/io", "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof line, f)) {
        unsigned long long v = 0;
        if (sscanf(line, "rchar: %llu", &v) == 1)           *rchar  = (UINT64)v;
        else if (sscanf(line, "read_bytes: %llu", &v) == 1) *rbytes = (UINT64)v;
    }
    fclose(f);
}

static void *gl_prepare_main(void *arg)
{
    (void)arg;
    UINT64 rc0 = 0, rb0 = 0, rc1 = 0, rb1 = 0;
    prep_io_bytes(&rc0, &rb0);
    int rc = gl_bringup(g_prep_fd, g_prep_w, g_prep_h);
    prep_io_bytes(&rc1, &rb1);

    /* ★이 한 줄이 처방을 가른다.  Mesa dlopen 닫힘은 ~217 MB (libLLVM 143 +
     * libgallium 43 + libicudata 31 …) 인데 mmap 이라 «만진 페이지만» 읽는다.
     * read_bytes 가 200 MB 대면 처리량 한계라 순서를 바꿔봐야 소용없고 «덜
     * 읽어야» 한다.  수십 MB 인데 2 s 가 걸렸다면 탐색(seek) 지배라 순차
     * 선반입이 듣는다. */
    serial_printf("[drmgl] prepare read: rchar=%d KB disk=%d KB\n",
                  (UINT64)((rc1 - rc0) / 1024), (UINT64)((rb1 - rb0) / 1024));
    host_boot_stamp(rc == 0 ? "  gl: async prepare done"
                            : "  gl: async prepare FAILED (CPU postfx stands)");
    return NULL;
}

int drm_gl_prepare(int drm_fd, uint32_t w, uint32_t h)
{
    if (!drm_gl_enabled()) return -1;      /* GPU 렌더러를 끈 경우(POSTFX_GL=0) — 아무것도 안 만든다 */

    if (g_active || g_prep_inflight) return 0;

    g_prep_fd = drm_fd; g_prep_w = w; g_prep_h = h;
    host_boot_stamp("  gl: prepare dispatched to worker (Mesa dlopen off the POST path)");
    if (pthread_create(&g_prep_thread, NULL, gl_prepare_main, NULL) != 0) {
        /* 워커가 없으면 여기서 인라인으로 세우지 «않는다» — 이 지점은 화면을
         * 막 잡은 직후라, 여기서 2.88 s 를 쓰면 POST 가 첫 프레임에서 멎는다.
         * 승격 때 예전처럼 인라인으로 세우면 되고, 그게 오늘의 동작이다. */
        serial_printf("[drmgl] prepare thread failed (%a) -- GL will be built "
                      "inline at promote\n", strerror(errno));
        return -1;
    }
    g_prep_inflight = 1;
    return 0;
}

/* 배달받기.  표시 스레드 전용. */
static void gl_prepare_join(void)
{
    if (!g_prep_inflight) return;
    host_boot_stamp("  gl: waiting for async prepare");
    pthread_join(g_prep_thread, NULL);
    g_prep_inflight = 0;
    host_boot_stamp("  gl: async prepare collected");
}

int drm_gl_init(int drm_fd, uint32_t w, uint32_t h)
{
    gl_prepare_join();

    if (g_active) {
        /* 준비물이 «지금 화면» 과 맞는지 확인하고 쓴다.  장치가 바뀌었거나
         * (fd) 모드가 바뀌었으면 (w/h) 그 GBM 서피스는 스캔아웃할 수 없다. */
        if (g_fd == drm_fd && g_w == w && g_h == h) {
            drm_gl_bind();
            g_live = 1;
            gl_postfx_publish();
            return 0;
        }
        serial_printf("[drmgl] prepared %ux%u on fd %d but the display wants "
                      "%ux%u on fd %d -- discarding and rebuilding inline\n",
                      (UINT64)g_w, (UINT64)g_h, (INT64)g_fd,
                      (UINT64)w, (UINT64)h, (INT64)drm_fd);
        teardown();
    }

    if (!drm_gl_enabled()) {
        serial_printf("[drmgl] GPU renderer off (POSTFX_GL=0) -- dumb-buffer + CPU postfx\n");
        return -1;
    }
    if (gl_bringup(drm_fd, w, h) != 0) return -1;
    drm_gl_bind();
    g_live = 1;
    gl_postfx_publish();
    return 0;
}

void drm_gl_bind(void)
{
    if (!g_active) return;
    if (!eglMakeCurrent(g_dpy, g_surf, g_surf, g_ctx))
        serial_printf("[drmgl] eglMakeCurrent(bind) failed (0x%x)\n",
                      (UINT64)eglGetError());
}

void drm_gl_unbind(void)
{
    if (!g_active) return;
    eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
}

void drm_gl_shutdown(void) { gl_prepare_join(); teardown(); }

int drm_gl_active(void) { return g_live; }

uint32_t drm_gl_swap_lock(void)
{
    if (!g_active) return 0;

    if (!eglSwapBuffers(g_dpy, g_surf)) {
        serial_printf("[drmgl] eglSwapBuffers failed (0x%x)\n", (UINT64)eglGetError());
        return 0;
    }
    struct gbm_bo *bo = gbm_surface_lock_front_buffer(g_gs);
    if (!bo) { serial_printf("[drmgl] lock_front_buffer failed\n"); return 0; }

    uint32_t fb_id = bo_to_fb_id(bo);
    if (!fb_id) { gbm_surface_release_buffer(g_gs, bo); return 0; }

    g_bo_pending = bo;
    return fb_id;
}

void drm_gl_retire(void)
{
    if (!g_active || !g_bo_pending) return;
    /* pending 이 화면에 올라갔으니 그 전에 올라가 있던 것은 이제 자유. */
    if (g_bo_scanout && g_bo_scanout != g_bo_pending)
        gbm_surface_release_buffer(g_gs, g_bo_scanout);
    g_bo_scanout = g_bo_pending;
    g_bo_pending = NULL;
}

static EGLSurface window_surface(struct gbm_surface *gs)
{
    PFNEGLCREATEPLATFORMWINDOWSURFACEEXTPROC mk =
        (PFNEGLCREATEPLATFORMWINDOWSURFACEEXTPROC)eglGetProcAddress("eglCreatePlatformWindowSurfaceEXT");
    return mk ? mk(g_dpy, g_cfg, gs, NULL) : eglCreateWindowSurface(g_dpy, g_cfg, (EGLNativeWindowType)gs, NULL);
}

int drm_gl_resize(uint32_t w, uint32_t h)
{
    if (!g_active) return -1;
    if (w == g_w && h == g_h) return 0;
    struct gbm_surface *gs = gbm_surface_create(g_gbm, w, h, GBM_FORMAT_XRGB8888, GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
    EGLSurface sf = gs ? window_surface(gs) : EGL_NO_SURFACE;
    if (sf == EGL_NO_SURFACE) {
        serial_printf("[drmgl] no %ux%u scanout surface (0x%x)\n", (UINT64)w, (UINT64)h, (UINT64)eglGetError());
        if (gs) gbm_surface_destroy(gs);
        teardown();
        return -1;
    }
    eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (g_bo_pending) gbm_surface_release_buffer(g_gs, g_bo_pending);
    if (g_bo_scanout) gbm_surface_release_buffer(g_gs, g_bo_scanout);
    g_bo_pending = g_bo_scanout = NULL;
    eglDestroySurface(g_dpy, g_surf);
    gbm_surface_destroy(g_gs);
    g_gs = gs; g_surf = sf; g_w = w; g_h = h;
    return 0;
}

void drm_gl_head2_drop(void)
{
    if (g_surf2 == EGL_NO_SURFACE) return;
    eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (g_bo2_pending) gbm_surface_release_buffer(g_gs2, g_bo2_pending);
    if (g_bo2_scanout) gbm_surface_release_buffer(g_gs2, g_bo2_scanout);
    g_bo2_scanout = g_bo2_pending = NULL;
    eglDestroySurface(g_dpy, g_surf2); g_surf2 = EGL_NO_SURFACE;
    gbm_surface_destroy(g_gs2); g_gs2 = NULL;
    g_w2 = g_h2 = 0;
}

void drm_gl_describe(char *buf, UINTN cap)
{
    if (!buf || !cap) return;
    snprintf(buf, cap, "gl=%d gbm=%p surf=%p scanout=%p",
             g_active, (void *)g_gbm, (void *)g_surf, (void *)g_bo_scanout);
}

/* ---- §dual-head head 2 ------------------------------------------------- */

int drm_gl_head2_init(uint32_t w, uint32_t h)
{
    if (!g_live || g_surf2 != EGL_NO_SURFACE) return g_surf2 != EGL_NO_SURFACE ? 0 : -1;
    g_gs2 = gbm_surface_create(g_gbm, w, h, GBM_FORMAT_XRGB8888,
                               GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
    if (!g_gs2) { serial_printf("[drmgl] head 2: gbm_surface_create %ux%u failed\n", (UINT64)w, (UINT64)h); return -1; }
    PFNEGLCREATEPLATFORMWINDOWSURFACEEXTPROC mk_surf =
        (PFNEGLCREATEPLATFORMWINDOWSURFACEEXTPROC)eglGetProcAddress("eglCreatePlatformWindowSurfaceEXT");
    g_surf2 = mk_surf ? mk_surf(g_dpy, g_cfg, g_gs2, NULL)
                      : eglCreateWindowSurface(g_dpy, g_cfg, (EGLNativeWindowType)g_gs2, NULL);
    if (g_surf2 == EGL_NO_SURFACE) {
        serial_printf("[drmgl] head 2: eglCreateWindowSurface failed (0x%x)\n", (UINT64)eglGetError());
        gbm_surface_destroy(g_gs2); g_gs2 = NULL;
        return -1;
    }
    g_w2 = w; g_h2 = h;
    serial_printf("[drmgl] head 2 (guest Monitor-2) on the GPU: %ux%u\n", (UINT64)w, (UINT64)h);
    return 0;
}

int drm_gl_head2_bind(uint32_t *w, uint32_t *h)
{
    if (g_surf2 == EGL_NO_SURFACE) return -1;
    if (!eglMakeCurrent(g_dpy, g_surf2, g_surf2, g_ctx)) {
        serial_printf("[drmgl] head 2: eglMakeCurrent failed (0x%x)\n", (UINT64)eglGetError());
        return -1;
    }
    *w = g_w2; *h = g_h2;
    return 0;
}

uint32_t drm_gl_head2_swap_lock(void)
{
    if (g_surf2 == EGL_NO_SURFACE) return 0;
    if (!eglSwapBuffers(g_dpy, g_surf2)) {
        serial_printf("[drmgl] head 2: eglSwapBuffers failed (0x%x)\n", (UINT64)eglGetError());
        return 0;
    }
    struct gbm_bo *bo = gbm_surface_lock_front_buffer(g_gs2);
    if (!bo) return 0;
    uint32_t fb_id = bo_to_fb_id(bo);
    if (!fb_id) { gbm_surface_release_buffer(g_gs2, bo); return 0; }
    g_bo2_pending = bo;
    return fb_id;
}

void drm_gl_head2_retire(void)
{
    if (!g_bo2_pending) return;
    if (g_bo2_scanout && g_bo2_scanout != g_bo2_pending)
        gbm_surface_release_buffer(g_gs2, g_bo2_scanout);
    g_bo2_scanout = g_bo2_pending;
    g_bo2_pending = NULL;
}
