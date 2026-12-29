#ifndef HOST_DRM_GL_H
#define HOST_DRM_GL_H

#include <efi.h>
#include <stdint.h>

/*
 * drm_gl.h — GBM/EGL 스캔아웃 경로 (어플라이언스/베어메탈 계층).
 *
 * DESIGN-LINUX-KVM-PIVOT §5.4 의 "최종 = DRM-KMS + GBM/EGL 로 효과 셰이더
 * + vsync flip" 중 컨텍스트 제공자 부분.  확대/AA/CRT 자체는 계층 무관인
 * render/gl_postfx.c 가 하고, 여기서는 그 셰이더가 그릴 곳 (KMS 가 스캔아웃
 * 할 수 있는 GPU 버퍼) 을 만들어 준다.
 *
 * 책임 분리:
 *   drm_gl.c — gbm_device / gbm_surface / EGL 컨텍스트, 프레임마다
 *              eglSwapBuffers → front bo lock → DRM fb_id 확보
 *   drm.c    — page-flip 제출과 vblank 대기 (기존 flip 부기를 그대로 씀)
 *
 * dumb-buffer 경로와의 관계: GBM 이 서면 CPU postfx + memcpy 는 아예 돌지
 * 않는다 (present 가 gl_postfx_active() 로 분기).  GBM/EGL 어느 단계든
 * 실패하면 0 이 아닌 값을 리턴하고 drm.c 는 기존 dumb-buffer 경로를 그대로
 * 쓴다 — GPU 경로는 최적화지 필수 경로가 아니다.
 *
 * ★기본값은 ON 이다 (2026-08-20).  실기 1600x900 풀옵션에서 CPU postfx 가
 * 예산의 92.5% 를 쓰고 틱 스킵률 57.3% 라는 실측이 근거이고, 켜는 비용(Mesa
 * dlopen)은 워커로 부팅 경로에서 빠졌다 — 근거는 drm_gl_enabled() 주석.
 * 끄려면 POSTFX_GL=0; 기기에서는 GRUB 의
 * `osaenv.POSTFX_GL=0` 로 굽기 없이 고를 수 있다.
 */

/* GPU 렌더러를 쓰기로 되어 있나 (POSTFX_GL).  ★게이트의 단일
 * 소유자 — drm_gl_init 이 이걸 보고, POST 체크리스트도 이걸 봐야 한다.  판단을
 * 복제하면(각자 getenv) 화면에 뜬 항목과 실제 동작이 갈라진다.
 * 아무것도 세우지 않고 아무것도 조사하지 않는다 — 순수 질의. */
int drm_gl_enabled(void);

/* GBM/EGL 을 «미리» 세워 둔다 — 워커 스레드로 던지고 즉시 리턴한다.
 * 0 = 던졌거나 이미 서 있음, -1 = GL 이 꺼져 있거나 스레드를 못 만듦
 * (그 경우 승격 때 예전처럼 인라인으로 선다 — 기능 손실은 없다).
 *
 * ★화면에는 아무 영향이 없다.  이 함수가 세우는 것은 GBM device/surface 와
 * EGL 컨텍스트·셰이더뿐이고, 모드셋도 flip 도 하지 않는다.  그래서 준비가
 * 도는 내내 표시 스레드는 dumb 버퍼로 계속 그린다 — POST 의 메모리
 * 카운트업과 나머지 OK 가 Mesa dlopen 과 «겹쳐서» 진행되는 이유다.
 *
 * 부를 시점: 디스플레이를 **최종 장치로** 잡은 직후.  준비물은 (fd, w, h)
 * 에 묶여 있어서 나중에 장치나 모드가 바뀌면 drm_gl_init 이 버리고 다시
 * 세운다 — 이르게 부를수록 그 낭비가 늘 뿐 틀리지는 않는다. */
int drm_gl_prepare(int drm_fd, uint32_t w, uint32_t h);

/* drm_fd 위에 GBM+EGL 을 세우고 컨텍스트를 이 스레드에 current 로 만든 뒤
 * gl_postfx_init 까지 마친다.  0 = 성공 (이후 gl_postfx_active() TRUE).
 * drm_gl_enabled() 가 거짓이면 GBM/EGL 을 건드리지 않고 즉시 -1.
 *
 * ★드는 쪽이 아니라 «받는 쪽» 이다: drm_gl_prepare 가 던져 둔 준비물이
 * 있으면 그것을 조인해 쓰고, 없으면 예전처럼 여기서 인라인으로 세운다.
 * 어느 쪽이든 리턴 시점의 계약은 같다 — 컨텍스트는 이 스레드에 current 이고,
 * 화면 경로(drm_gl_active / gl_postfx_active)가 그때 공개된다.  ∴ 이 함수는
 * 표시 스레드에서, 스캔아웃 전환과 같은 구간에서 불러야 한다. */
int drm_gl_init(int drm_fd, uint32_t w, uint32_t h);

/* 화면 경로가 GL 로 넘어가 있나 (fb_flush 의 분기).  준비만 된 상태는
 * 거짓이다 — drm_gl_init 이 전환과 함께 공개해야 참이 된다. */
int drm_gl_active(void);

/* 이번 프레임을 내보낸다: eglSwapBuffers → front buffer lock → 그 bo 에
 * 대응하는 DRM fb_id 반환 (0 = 실패).  반환된 fb_id 로 호출자가 page-flip
 * 을 건다. */
uint32_t drm_gl_swap_lock(void);

/* 직전 스캔아웃 bo 를 GBM 에 반납.  flip 이 완료되어 그 버퍼가 더 이상
 * 스캔아웃되지 않게 된 뒤에 호출해야 한다 (drm.c 의 drain_flip 직후). */
void drm_gl_retire(void);

/* EGL 컨텍스트를 *이 스레드* 에 붙이고 뗀다.
 *
 * EGL 컨텍스트는 한 번에 한 스레드에서만 current 다.  그런데 present_frame
 * 은 국면에 따라 다른 스레드에서 돈다 — POST 동안은 메인 스레드가
 * present_now 로 직접 (present.c 의 g_worker_suspended), 그 뒤로는 present
 * 워커가.  init 때 한 번 current 로 만들어 두면 다른 국면에서 eglSwapBuffers
 * 가 통째로 EGL_BAD_SURFACE 로 떨어진다 (실기에서 POST 화면이 갱신되지 않고
 * 멈춰 보이던 원인).
 *
 * 그래서 프레임마다 붙였다 뗀다.  동시 진입은 present.c 의 presenting 가드가
 * 이미 막고 있으므로, 여기서 옮기는 것은 소유 스레드뿐이다. */
void drm_gl_bind(void);
void drm_gl_unbind(void);

/* GBM/EGL 자원 해제 (초기 modeset 실패 시 dumb 경로로 되돌아갈 때). */
/* §mon-follow — the picture goes to an output of another size: new scanout surfaces, same context (shaders, textures).
 * No flip may be in flight.  0 = ok; on failure the renderer is gone (as drm_gl_shutdown). */
int  drm_gl_resize(uint32_t w, uint32_t h);
void drm_gl_head2_drop(void);
void drm_gl_shutdown(void);

/* §dual-head (DESIGN-DUAL-HEAD §4.1) — head 2 = guest Monitor-2's own output.
 * A second gbm surface + EGL surface on the SAME context and config; drm.c draws it
 * on the present thread (host_display_head2_tick) with gl_postfx head 1 and flips it
 * onto the CRTC drm_spare.c lit.  init: after drm_gl_init (live).  bind makes its
 * surface current (unbind = drm_gl_unbind).  swap_lock / retire as for head 1. */
int      drm_gl_head2_init(uint32_t w, uint32_t h);
int      drm_gl_head2_bind(uint32_t *w, uint32_t *h);
uint32_t drm_gl_head2_swap_lock(void);
void     drm_gl_head2_retire(void);

/* 상태 덤프용 — 한 줄 요약을 buf 에 채운다. */
void drm_gl_describe(char *buf, UINTN cap);

#endif /* HOST_DRM_GL_H */
