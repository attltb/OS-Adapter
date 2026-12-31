#ifndef RENDER_GL_POSTFX_H
#define RENDER_GL_POSTFX_H

#include "render/surface.h"
#include "config/setup_cfg.h"

/*
 * gl_postfx.h — postfx 의 GPU 경로 (GLES 3.0 fragment shader).
 *
 * postfx.c 와 같은 일을 한다: 합성된 surface 를 정책대로 확대/중앙정렬
 * 하고 AA 와 CRT 효과를 입혀 디스플레이에 낸다.  다른 점은 픽셀 루프가
 * CPU 가 아니라 GPU 라는 것뿐 — 정책 해석 (dst rect, CRT dim 계수) 은
 * render/scale_geom.h 로 CPU 경로와 공유한다.
 *
 * 이 모듈은 GL 컨텍스트를 만들지 않는다.  호출자 (host/sdl_fb.c,
 * host/drm.c) 가 자기 방식 (SDL_GL / EGL+GBM) 으로 컨텍스트를 만들어
 * current 로 만든 뒤 gl_postfx_init 을 부른다.  swap/page-flip 도
 * 호출자 몫 — 여기서는 default framebuffer 에 그리기만 한다.
 *
 * 스레드 규약: 그리기·정책 함수는 컨텍스트를 current 로 쥔 스레드에서만
 * 호출한다 (평소 present worker).  ★예외는 gl_postfx_init 하나 — 부팅 때는
 * GL prepare 워커가 컨텍스트를 current 로 쥐고 부른다.  그래서 «만들기» 와
 * «합성기에 공개하기» 가 분리돼 있다 (gl_postfx_publish 참조).
 *
 * GL 을 못 올리는 머신 (드라이버 없음 / Mesa 없음 / 소프트웨어 GL 이
 * 더 느림) 에서는 init 이 FALSE 를 리턴하고 호출자가 CPU postfx 로
 * 폴백한다 — GPU 경로는 최적화지 필수 경로가 아니다.
 */

/* 컨텍스트가 current 인 상태에서 호출.  프로그램/텍스처/VAO 생성.
 * 실패 시 FALSE (호출자는 CPU postfx 로 폴백).
 *
 * ★이것만으로는 합성기가 GPU 경로를 타지 않는다 — gl_postfx_publish 를
 * 부를 때까지 gl_postfx_active() 는 FALSE 다.  부팅 경로에서 이 함수는
 * 워커 스레드에서 돌고, 화면 전환은 표시 스레드가 결정하기 때문이다. */
BOOLEAN gl_postfx_init(void);

/* POSTFX_GL=0|1|force — postfx 를 GPU 로 돌리나.  ★백엔드(SDL·DRM) 공통의 단일
 * 선택기다: 한 바이너리는 둘 중 하나만 쓰므로 같은 이름이 dev 와 기기에 똑같이 닿는다.
 *   0      CPU postfx (GL 을 조사조차 안 한다)
 *   1      GPU 시도 — 소프트웨어 래스터라이저면 거절하고 CPU (기본)
 *   force  소프트웨어 래스터라이저여도 GPU (GL 경로를 GPU 없이 돌려 볼 때)
 * 모르는 값은 경고하고 1. */
enum { POSTFX_GL_OFF = 0, POSTFX_GL_ON = 1, POSTFX_GL_FORCE = 2 };
int postfx_gl_mode(void);

/* GPU 경로가 살아있나 — present 가 CPU/GPU 분기에 쓴다.
 * = «만들어졌고 + 공개됐다». */
BOOLEAN gl_postfx_active(void);

/* ★표시 스레드에서만.  만들어 둔 GPU 경로를 합성기에 공개/회수한다.
 * publish 는 스캔아웃 전환(drmModeSetCrtc)과 같은 스레드의 같은 구간에서
 * 불러야 한다 — 그 사이에 다른 프레임이 끼어들 창이 없어야 하므로.
 * retract 는 컨텍스트를 헐 때 (drm_gl 의 teardown). */
void gl_postfx_publish(void);
void gl_postfx_retract(void);

/* CPU 쪽 postfx_set_display_policy 와 같은 계약.  live 정책을 갱신. */
void gl_postfx_set_policy(stretch_mode_t mode, scale_cap_t cap,
                          BOOLEAN aa,
                          BOOLEAN crt,
                          crt_strength_t crt_scanline,
                          crt_strength_t crt_mask);

/* src 를 default framebuffer (fbw x fbh) 에 그린다.  swap 은 호출자. */
void gl_postfx_draw(const surface_t *src, UINT32 fbw, UINT32 fbh);

/* §v3d — head 0 from an external GL texture (render/ext_scanout.h: the guest GPU's scanout imported as a dma-buf):
 * the picture is (uw x uh) at (ox, oy) of the (tw x th) texture, counted from the top.  swap_rb = it samples as r,g,b
 * (an EGL import);  flip = the texture's row 0 is the picture's bottom (GL-rendered);  cur = the cursor plane blended
 * at source resolution (NULL = none), cur_changed = its image changed (upload).  Same policy, scaling, AA and CRT as
 * gl_postfx_draw. */
struct ext_cursor_s;
void gl_postfx_draw_ext(unsigned tex, UINT32 tw, UINT32 th, UINT32 ox, UINT32 oy, UINT32 uw, UINT32 uh, BOOLEAN swap_rb,
                        BOOLEAN flip, const struct ext_cursor_s *cur, BOOLEAN cur_changed, UINT32 fbw, UINT32 fbh);

/* §dual-head — head 1 = guest Monitor-2's own host output (DESIGN-DUAL-HEAD §4.1).
 * The unsuffixed calls are head 0.  Same context, its own surface made current by
 * the backend; the program and VAO are shared, the texture and policy are the
 * head's.  Head 1's texture is made on its first draw. */
void gl_postfx_set_policy_head(UINT32 head, stretch_mode_t mode, scale_cap_t cap,
                               BOOLEAN aa, BOOLEAN crt,
                               crt_strength_t crt_scanline, crt_strength_t crt_mask);
void gl_postfx_draw_head(UINT32 head, const surface_t *src, UINT32 fbw, UINT32 fbh);

/* The log screen (render/logscreen.h): src pixel for pixel, whatever the machine's settings. */
void gl_postfx_draw_plain(const surface_t *src, UINT32 fbw, UINT32 fbh);

/* One-shot geometry dump — CPU 쪽 postfx_dump_geometry 의 GPU 대응. */
void gl_postfx_dump_geometry(const surface_t *src, UINT32 fbw, UINT32 fbh);

/* ---- CPU/GPU 동등성 오라클 (POSTFX_VERIFY=1[,<접두사>]) -------
 *
 * 두 경로가 같은 화면을 만드는지 재는 방법은 두 번 실행해 스크린샷을
 * 비교하는 것이 아니라, *같은 프레임* 에 둘 다 돌려보는 것이다 — 그러면
 * 소스 픽셀이 정의상 동일해서 실행 간 타이밍 차이가 결과에 섞이지
 * 않는다.  verify 가 켜지면 present 가 프레임마다 CPU postfx 로
 * fb.backbuf 를 갱신하고 GPU 로도 그린 뒤 이 함수로 대조한다.
 *
 * 느리다 (glReadPixels 가 파이프라인을 동기화).  디버그 전용. */
BOOLEAN gl_postfx_verify_enabled(void);

/* cpu_fb = CPU 경로가 만든 프레임버퍼 (fb.backbuf).  GL default
 * framebuffer 를 읽어 비교하고 통계를 로그로 낸다. */
void gl_postfx_verify(const surface_t *src,
                      const UINT32 *cpu_fb, UINT32 stride,
                      UINT32 fbw, UINT32 fbh);

#endif /* RENDER_GL_POSTFX_H */
