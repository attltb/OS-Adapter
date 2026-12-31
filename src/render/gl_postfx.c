/*
 * gl_postfx.c — postfx 의 GPU 경로 (GLES 3.0).
 *
 * 합성 surface 를 텍스처로 올리고 dst rect 를 viewport 로 삼아 화면을
 * 덮는 사각형 하나를 그린다.  확대/AA 는 텍스처 샘플러가, CRT 는
 * fragment shader 가 한다.  CPU 경로 (postfx.c) 의 인너 루프 세 개
 * (blit_integer / blit_dst_driven_nn / blit_dst_driven) 가 여기서는
 * 샘플러 필터 + uniform 한 줄로 접힌다.
 *
 * ---- CPU 경로와 픽셀을 맞추는 지점 ----
 *
 * 1. 샘플 좌표.  CPU 는 dst 인덱스 dx 에 대해
 *        sx = (dx + 0.5) * uw / dw - 0.5
 *    을 Q.8 로 계산한다 (LUT 의 sx_q).  GL 은 texture() 에 넘긴 uv 를
 *    텍셀 공간 t = uv * tex_size 로 바꾼 뒤
 *        LINEAR  : t - 0.5 를 보간 기준으로 사용
 *        NEAREST : floor(t) 텍셀 선택
 *    한다.  그래서 t = (dx + 0.5) * uw / dw 로 넘기면
 *        AA on  → GL 이 알아서 -0.5 → CPU 의 sx 와 정확히 같음
 *        AA off → CPU 는 floor(sx) 를 쓰므로 t 에 -0.5 를 미리 태워야
 *                 floor 가 일치 (u_nearest_bias)
 *    INTEGER 배율은 dw = uw*scale 이라 bias 없이 floor(dx/scale) 로
 *    떨어진다 = CPU 의 source-driven 복제와 동일.
 *
 * 2. 경계 clamp.  CPU 는 sx 를 [0, uw-1] 로 clamp 하고 sx_i1 을
 *    min(sx_i+1, uw-1) 로 묶는다.  텍스처를 정확히 uw×uh 로 잡고
 *    CLAMP_TO_EDGE 를 쓰면 GL 이 같은 결과를 낸다 — 그래서 used 크기가
 *    바뀔 때마다 텍스처를 재할당한다 (여유 있게 크게 잡아두면
 *    CLAMP_TO_EDGE 가 used 바깥의 stale 픽셀을 물어온다).
 *
 * 3. CRT 는 화면 좌표 효과다 (src 가 아니라 fb 의 행/열 기준).  CPU 는
 *    fb_dy & 1 과 fb_x % 3 을 쓴다.  gl_FragCoord 는 y 가 아래에서
 *    위로 가므로 fy = fbh - gl_FragCoord.y 로 뒤집어 위에서 센 행을
 *    복원한다 (floor(fy) == CPU 의 fb_dy).
 *
 * 4. 픽셀 포맷.  surface 는 UINT32 0x00RRGGBB — 리틀엔디언 바이트로는
 *    [B,G,R,0] 이라 GL_RGBA/UNSIGNED_BYTE 로 올리면 채널이 뒤집힌다.
 *    셰이더에서 .bgr 로 되돌린다 (필터링은 채널 순열과 교환법칙이
 *    성립하므로 필터 전후 어디서 스위즐하든 결과 동일).
 *
 * 남는 차이는 CPU 의 Q.8/Q.16 절삭 대 GPU 의 float → 8bit 양자화뿐으로,
 * 채널당 최대 1 LSB 다.  기하 (dst rect) 와 NEAREST 텍셀 선택은 완전히
 * 일치한다.
 *
 * swap_rb 는 GPU 경로에 없다 — CPU 경로의 swap_rb 는 우리가 직접
 * 프레임버퍼 워드를 조립할 때 필요한 것이고, 여기서는 출력 포맷을
 * 윈도우/EGL config 가 정하고 GL 이 맞춰준다.
 */

#include "config/host_cfg.h"    /* gpu_postfx — the computer layer */
#include "render/gl_postfx.h"
#include "render/scale_geom.h"
#include "render/ext_scanout.h"
#include "tools/serial.h"

#include <GLES3/gl3.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>        /* strstr — software-renderer detection */

/* ---- heads ----------------------------------------------------------
 *
 * A head = one host output and what it shows: its live policy (CPU 쪽 postfx 와
 * 같은 계약) and its own source texture.  Head 0 is the main display — every
 * unsuffixed function below is head 0.  Head 1 is guest Monitor-2's own host
 * output (§dual-head, DESIGN-DUAL-HEAD §4.1): the backend makes its second
 * surface current with the SAME context and calls the _head(1, …) forms, so the
 * program and VAO are shared and only the texture and the policy are per head. */
typedef struct {
    stretch_mode_t mode;
    scale_cap_t    cap;
    BOOLEAN        aa, crt;
    UINT16         scan_dim, mask_dim;
    /* [row parity][m_idx] 별 RGB 배율 — CPU 의 crt_combined_* 를 0..1 로
     * 정규화한 것.  셰이더에 vec3 6 개로 넘긴다. */
    float          crt_mul[6][3];
    GLuint         tex;
    GLuint         tex_w, tex_h;         /* 현재 텍스처 크기 (= 직전 used) */
    GLint          last_filter;
} gl_head_t;

#define GL_HEADS 3            /* 0 · 1 = the guest's monitors · 2 = the log screen (gl_postfx_draw_plain) */
static gl_head_t g_head[GL_HEADS] = {
    { .mode = STRETCH_MODE_INTEGER, .cap = SCALE_CAP_AUTO, .scan_dim = 256, .mask_dim = 256, .last_filter = -1 },
    { .mode = STRETCH_MODE_INTEGER, .cap = SCALE_CAP_AUTO, .scan_dim = 256, .mask_dim = 256, .last_filter = -1 },
    { .mode = STRETCH_MODE_INTEGER, .cap = SCALE_CAP_AUTO, .scan_dim = 256, .mask_dim = 256, .last_filter = -1 },
};

/* ---- GL objects ---------------------------------------------------- */

/* ★두 플래그다.  built = GL 객체가 존재한다 (컨텍스트를 current 로 쥔
 * 스레드가 세운다 — 부팅 때는 GL prepare 워커).  published = 합성기가 GL
 * 분기를 타도 된다 (표시 스레드만 켠다, drm_gl_init 의 조인 직후).
 *
 * 하나로 두면 워커가 마지막 객체를 만드는 순간 표시 스레드의 다음 프레임이
 * 곧바로 GL 분기로 들어간다 — 아직 모드셋 전이고 컨텍스트는 워커가 current
 * 로 쥐고 있어, eglMakeCurrent 가 BAD_ACCESS 로 떨어지거나 (더 나쁘면)
 * 성공해서 «아직 스캔아웃되지 않는» EGL 서피스에 그리기 시작한다.  그러면
 * CPU 경로를 버린 채 화면이 POST 중간에 얼어붙는다. */
static BOOLEAN built;
static BOOLEAN published;
static GLuint  prog, vao;

static GLint u_tex, u_dst_origin, u_dst_size, u_src_size, u_fbh;
static GLint u_nearest_bias, u_crt, u_crt_mul;
static GLint u_swap, u_flip, u_tex_off, u_tex_size, u_cur, u_cur_on, u_cur_org;   /* §v3d — external texture · cursor */
static GLuint cur_tex;                                                /* §v3d — 64x64 cursor image */

/* ---- shaders ------------------------------------------------------- */

static const char *VS_SRC =
"#version 300 es\n"
"void main() {\n"
"    /* 화면을 덮는 삼각형 스트립 4 정점 — VBO 없이 gl_VertexID 로. */\n"
"    vec2 p = vec2((gl_VertexID == 1 || gl_VertexID == 3) ? 1.0 : -1.0,\n"
"                  (gl_VertexID >= 2) ? 1.0 : -1.0);\n"
"    gl_Position = vec4(p, 0.0, 1.0);\n"
"}\n";

static const char *FS_SRC =
"#version 300 es\n"
"precision highp float;\n"
"uniform sampler2D u_tex;\n"
"uniform vec2  u_dst_origin;    /* dst rect 좌상단, fb 좌표 (위에서 센 y) */\n"
"uniform vec2  u_dst_size;\n"
"uniform vec2  u_src_size;      /* used w,h = 텍스처 크기 */\n"
"uniform float u_fbh;\n"
"uniform float u_nearest_bias;  /* dst-driven NEAREST 일 때 -0.5 */\n"
"uniform int   u_crt;\n"
"uniform vec3  u_crt_mul[6];    /* [row*3 + m] */\n"
"uniform int   u_swap;          /* §v3d: 1 = the texture samples as r,g,b (an imported XRGB8888) */\n"
"uniform int   u_flip;          /* §v3d: 1 = row 0 of the texture is the picture's bottom */\n"
"uniform vec2  u_tex_off;       /* §v3d: the picture's top-left in the texture (texels, top-down) */\n"
"uniform vec2  u_tex_size;      /* the texture's size (texels) */\n"
"uniform sampler2D u_cur;       /* §v3d: the cursor plane (64x64, B,G,R,A bytes) */\n"
"uniform int   u_cur_on;\n"
"uniform vec2  u_cur_org;       /* its top-left in source pixels */\n"
"out vec4 o_color;\n"
"void main() {\n"
"    float fx = gl_FragCoord.x;          /* 이미 픽셀 중심 (+0.5) */\n"
"    float fy = u_fbh - gl_FragCoord.y;  /* 위에서 센 행 중심 */\n"
"\n"
"    vec2 d = vec2(fx, fy) - u_dst_origin;\n"
"    vec2 t = d * (u_src_size / u_dst_size) + u_nearest_bias;\n"
"\n"
"    vec2 tc = t + u_tex_off;\n"
"    if (u_flip != 0) tc.y = u_tex_size.y - tc.y;\n"
"    vec4 s = texture(u_tex, tc / u_tex_size);\n"
"    vec3 c = (u_swap != 0) ? s.rgb : s.bgr;\n"
"    if (u_cur_on != 0) {\n"
"        ivec2 q = ivec2(floor(d * (u_src_size / u_dst_size) - u_cur_org));\n"
"        if (q.x >= 0 && q.y >= 0 && q.x < 64 && q.y < 64) {\n"
"            vec4 k = texelFetch(u_cur, q, 0).bgra;\n"
"            c = mix(c, k.rgb, k.a);\n"
"        }\n"
"    }\n"
"\n"
"    if (u_crt != 0) {\n"
"        int row = int(mod(floor(fy), 2.0));\n"
"        int m   = int(mod(floor(fx), 3.0));\n"
"        c *= u_crt_mul[row * 3 + m];\n"
"    }\n"
"    o_color = vec4(c, 1.0);\n"
"}\n";

/* ---- helpers ------------------------------------------------------- */

static GLuint compile(GLenum type, const char *src, const char *what)
{
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        GLsizei n = 0;
        glGetShaderInfoLog(s, (GLsizei)sizeof(log) - 1, &n, log);
        log[n] = 0;
        serial_printf("[glfx] %s shader compile failed: %s\n", what, log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

/* used 크기가 바뀌면 텍스처를 그 크기로 정확히 재할당.  CLAMP_TO_EDGE
 * 가 used 경계에서 CPU 경로와 같게 동작하려면 텍스처가 딱 맞아야 한다
 * (파일 머리 주석 2 번). */
static BOOLEAN ensure_tex(gl_head_t *h, UINT32 uw, UINT32 uh)
{
    if (h->tex && h->tex_w == uw && h->tex_h == uh) return TRUE;
    if (!h->tex) {                       /* head 1's — made on its first frame */
        glGenTextures(1, &h->tex);
        if (!h->tex) { serial_printf("[glfx] texture gen failed\n"); return FALSE; }
    }

    glBindTexture(GL_TEXTURE_2D, h->tex);
    /* 이전 에러 비우고 시작 — ★상한: current 컨텍스트가 없으면 glGetError 는 끝없이 GL_INVALID_OPERATION 을 낸다
     * (§gl-handoff · 11-27 POST 멈춤).  비워지지 않으면 이 프레임은 GPU 로 안 그린다. */
    {   int n = 0;
        while (glGetError() != GL_NO_ERROR)
            if (++n >= 64) {
                static BOOLEAN said;
                if (!said) { said = TRUE; serial_printf("[glfx] ★GL errors do not clear (no current context?) — frame skipped\n"); }
                return FALSE;
            }
    }
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)uw, (GLsizei)uh, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    if (glGetError() != GL_NO_ERROR) {
        serial_printf("[glfx] texture alloc %ux%u failed\n",
                      (UINT64)uw, (UINT64)uh);
        return FALSE;
    }
    h->tex_w = uw;
    h->tex_h = uh;
    h->last_filter = -1;     /* 새 텍스처 객체 상태 — 필터 다시 설정 */
    return TRUE;
}

/* ---- public -------------------------------------------------------- */

/* TRUE when the GL context is a software rasterizer (llvmpipe / softpipe /
 * swrast).  Then "GPU postfx" is a misnomer: the scaling/AA/CRT pass runs on the
 * CPU through LLVM, and it is markedly SLOWER than our own postfx.c — measured
 * under QEMU (bochs-drm has no 3D engine, so Mesa lands on llvmpipe): the whole
 * frame cost moved into eglSwapBuffers, 40-425 ms per present against ~1 ms of
 * compositing, which present.c's budget logic then turned into 2-25 dropped
 * frames each time.  The screen held a stale image while the guest ran on.
 *
 * So refuse the GL path here and let the CPU path run.  This is not a QEMU
 * special case: any host without a real GL driver should take the fast route.
 * POSTFX_GL=force overrides — the GL branch still needs to be exercisable
 * somewhere, and a software renderer is the only way to do that without real
 * hardware. */
static BOOLEAN renderer_is_software(const char *rend)
{
    if (!rend) return FALSE;
    return strstr(rend, "llvmpipe") || strstr(rend, "softpipe") ||
           strstr(rend, "swrast")   || strstr(rend, "SWR");
}

int postfx_gl_mode(void)
{
    static int mode = -1;
    if (mode < 0) {
        const char *e = getenv("POSTFX_GL");
        /* No env: this computer's GPU Rendering (host_cfg.h — Manager ▶ This Computer Only). */
        if (!e || !*e) e = host_cfg_get()->gpu_postfx ? "1" : "0";
        if (!strcmp(e, "1"))               mode = POSTFX_GL_ON;
        else if (!strcmp(e, "0"))          mode = POSTFX_GL_OFF;
        else if (!strcmp(e, "force"))      mode = POSTFX_GL_FORCE;
        else {
            mode = POSTFX_GL_ON;
            serial_printf("[glfx] POSTFX_GL='%a' — expected 0|1|force; using 1\n", e);
        }
    }
    return mode;
}

BOOLEAN gl_postfx_init(void)
{
    if (built) return TRUE;
    cur_tex = 0;                    /* §v3d — a new context: the old cursor texture went with the old one */

    /* Check the renderer BEFORE building any GL objects — a software context
     * would compile and link fine, and only reveal itself as a 40 ms swap. */
    {
        const char *rend = (const char *)glGetString(GL_RENDERER);
        BOOLEAN force = (postfx_gl_mode() == POSTFX_GL_FORCE);
        if (renderer_is_software(rend) && !force) {
            serial_printf("[glfx] GL_RENDERER=%a is a SOFTWARE rasterizer -- "
                          "declining the GPU path (our CPU postfx is faster); "
                          "POSTFX_GL=force to override\n", rend ? rend : "?");
            return FALSE;
        }
        if (renderer_is_software(rend))
            serial_printf("[glfx] POSTFX_GL=force: taking the GL path on a "
                          "SOFTWARE rasterizer (%a) -- expect dropped frames\n",
                          rend ? rend : "?");
    }

    GLuint vs = compile(GL_VERTEX_SHADER, VS_SRC, "vertex");
    if (!vs) return FALSE;
    GLuint fs = compile(GL_FRAGMENT_SHADER, FS_SRC, "fragment");
    if (!fs) { glDeleteShader(vs); return FALSE; }

    prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);

    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512];
        GLsizei n = 0;
        glGetProgramInfoLog(prog, (GLsizei)sizeof(log) - 1, &n, log);
        log[n] = 0;
        serial_printf("[glfx] program link failed: %s\n", log);
        glDeleteProgram(prog);
        prog = 0;
        return FALSE;
    }

    u_tex          = glGetUniformLocation(prog, "u_tex");
    u_dst_origin   = glGetUniformLocation(prog, "u_dst_origin");
    u_dst_size     = glGetUniformLocation(prog, "u_dst_size");
    u_src_size     = glGetUniformLocation(prog, "u_src_size");
    u_fbh          = glGetUniformLocation(prog, "u_fbh");
    u_nearest_bias = glGetUniformLocation(prog, "u_nearest_bias");
    u_crt          = glGetUniformLocation(prog, "u_crt");
    u_crt_mul      = glGetUniformLocation(prog, "u_crt_mul");
    u_swap         = glGetUniformLocation(prog, "u_swap");
    u_flip         = glGetUniformLocation(prog, "u_flip");
    u_tex_off      = glGetUniformLocation(prog, "u_tex_off");
    u_tex_size     = glGetUniformLocation(prog, "u_tex_size");
    u_cur          = glGetUniformLocation(prog, "u_cur");
    u_cur_on       = glGetUniformLocation(prog, "u_cur_on");
    u_cur_org      = glGetUniformLocation(prog, "u_cur_org");

    /* GLES 3.0 은 VAO 0 도 유효하지만 명시적으로 하나 잡아둔다 — 나중에
     * desktop GL core 컨텍스트로 올려도 그대로 동작하도록. */
    glGenVertexArrays(1, &vao);
    glGenTextures(1, &g_head[0].tex);
    if (!vao || !g_head[0].tex) {
        serial_printf("[glfx] vao/texture gen failed\n");
        return FALSE;
    }

    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);

    built = TRUE;
    const char *rend = (const char *)glGetString(GL_RENDERER);
    serial_printf("[glfx] GPU postfx online (GL_RENDERER=%a)\n",
                  rend ? rend : "?");
    return TRUE;
}

BOOLEAN gl_postfx_active(void) { return published; }

/* 표시 스레드 전용.  publish 는 «만들어진 것» 만 공개한다 — 실패한 빌드를
 * 무조건 TRUE 로 켜면 죽은 컨텍스트로 그리러 간다. */
void gl_postfx_publish(void) { published = built; }

/* 컨텍스트가 헐린다 (모드셋 실패 폴백 / 준비물 폐기).  객체는 컨텍스트와
 * 함께 죽으므로 핸들과 파생 캐시까지 전부 되돌린다 — 여기서 tex_w/tex_h 를
 * 안 지우면 다음 빌드가 «이미 그 크기» 라 여겨 ensure_tex 가 할당을
 * 건너뛰고, 죽은 텍스처 이름에 업로드하게 된다. */
void gl_postfx_retract(void)
{
    built = published = FALSE;
    prog = vao = 0;
    for (int i = 0; i < GL_HEADS; i++) {
        g_head[i].tex = g_head[i].tex_w = g_head[i].tex_h = 0;
        g_head[i].last_filter = -1;
    }
}

void gl_postfx_set_policy(stretch_mode_t mode, scale_cap_t cap,
                          BOOLEAN aa,
                          BOOLEAN crt,
                          crt_strength_t crt_scanline,
                          crt_strength_t crt_mask)
{
    gl_postfx_set_policy_head(0, mode, cap, aa, crt, crt_scanline, crt_mask);
}

void gl_postfx_set_policy_head(UINT32 head, stretch_mode_t mode, scale_cap_t cap,
                               BOOLEAN aa, BOOLEAN crt,
                               crt_strength_t crt_scanline, crt_strength_t crt_mask)
{
    if (head >= GL_HEADS) return;
    gl_head_t *h = &g_head[head];
    h->mode = mode;
    h->cap  = cap;
    h->aa   = aa;

    UINT16 scan_dim = scale_geom_scanline_dim(crt_scanline);
    UINT16 mask_dim = scale_geom_mask_dim(crt_mask);
    h->scan_dim = scan_dim;
    h->mask_dim = mask_dim;

    /* CPU 경로 postfx_set_display_policy 와 같은 조합 (scan × mask ×
     * 채널선택).  거기선 Q.16 정수, 여기선 0..1 float.
     *   m=0: R 주채널, G/B dim   m=1: G 주채널   m=2: B 주채널
     *   row 0 (짝수행) full, row 1 (홀수행) scan dim */
    const UINT16 sc[2] = { 256, scan_dim };
    const UINT16 mr[3] = { 256,      mask_dim, mask_dim };
    const UINT16 mg[3] = { mask_dim, 256,      mask_dim };
    const UINT16 mb[3] = { mask_dim, mask_dim, 256      };

    for (int row = 0; row < 2; row++) {
        for (int m = 0; m < 3; m++) {
            float s = (float)sc[row] / 256.0f;
            h->crt_mul[row * 3 + m][0] = s * (float)mr[m] / 256.0f;
            h->crt_mul[row * 3 + m][1] = s * (float)mg[m] / 256.0f;
            h->crt_mul[row * 3 + m][2] = s * (float)mb[m] / 256.0f;
        }
    }

    /* Master Off 거나 두 강도 모두 Off 면 곱셈 자체를 건너뛴다 (CPU 의
     * apply_crt early-return 과 같은 게이트). */
    h->crt = crt && (scan_dim != 256 || mask_dim != 256);
}

static void draw_common(gl_head_t *h, GLuint tex, UINT32 uw, UINT32 uh, UINT32 ox, UINT32 oy, UINT32 tw, UINT32 th,
                        BOOLEAN swap, BOOLEAN flip, const ext_cursor_t *cur, UINT32 fbw, UINT32 fbh,
                        UINT32 off_x, UINT32 off_y, UINT32 dw, UINT32 dh, BOOLEAN track_filter);

/* §v3d — head 0 from an external texture (an imported dma-buf of the guest GPU's scanout).  See gl_postfx.h. */
void gl_postfx_draw_ext(unsigned tex, UINT32 tw, UINT32 th, UINT32 ox, UINT32 oy, UINT32 uw, UINT32 uh, BOOLEAN swap_rb,
                        BOOLEAN flip, const ext_cursor_t *cur, BOOLEAN cur_changed, UINT32 fbw, UINT32 fbh)
{
    if (!built || !tex || !uw || !uh || !tw || !th || ox + uw > tw || oy + uh > th || !fbw || !fbh) return;
    gl_head_t *h = &g_head[0];
    UINT32 off_x, off_y, dw, dh;
    scale_geom_dst_rect(h->mode, h->cap, uw, uh, fbw, fbh, &off_x, &off_y, &dw, &dh);
    if (dw == 0 || dh == 0) return;
    scale_geom_publish_view(uw, uh, dw, dh);   /* §mouse-host */
    if (cur && (cur_changed || !cur_tex)) {
        if (!cur_tex) {
            glGenTextures(1, &cur_tex);
            glBindTexture(GL_TEXTURE_2D, cur_tex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        }
        glBindTexture(GL_TEXTURE_2D, cur_tex);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 64, 64, GL_RGBA, GL_UNSIGNED_BYTE, cur->argb);
    }
    draw_common(h, (GLuint)tex, uw, uh, ox, oy, tw, th, swap_rb, flip, cur, fbw, fbh, off_x, off_y, dw, dh, FALSE);
}

void gl_postfx_draw(const surface_t *src, UINT32 fbw, UINT32 fbh)
{
    gl_postfx_draw_head(0, src, fbw, fbh);
}

void gl_postfx_draw_plain(const surface_t *src, UINT32 fbw, UINT32 fbh)
{
    gl_postfx_draw_head(2, src, fbw, fbh);      /* no policy is ever set on it: whole pixels, no AA, no CRT */
}

void gl_postfx_draw_head(UINT32 head, const surface_t *src, UINT32 fbw, UINT32 fbh)
{
    if (!built || !src || !src->pixels || head >= GL_HEADS) return;
    gl_head_t *h = &g_head[head];

    UINT32 uw = src->used.w;
    UINT32 uh = src->used.h;
    if (uw == 0 || uh == 0 || fbw == 0 || fbh == 0) return;

    UINT32 off_x, off_y, dw, dh;
    scale_geom_dst_rect(h->mode, h->cap, uw, uh, fbw, fbh,
                        &off_x, &off_y, &dw, &dh);
    if (dw == 0 || dh == 0) return;
    if (head == 0) scale_geom_publish_view(uw, uh, dw, dh);   /* §mouse-host */

    if (!ensure_tex(h, uw, uh)) return;

    /* 전체 업로드.  CPU 경로는 dirty rect 만 다시 칠해 per-pixel 비용을
     * 아꼈지만, 여기서 비싼 건 픽셀 연산이 아니라 PCIe 전송이고 부분
     * 업로드는 dirty rect 관리를 GPU 경로에도 복제해야 한다.  used
     * 전체를 올리는 편이 단순하고, 1600x1200 32bpp = 7.7MB 로 60Hz 에서도
     * 여유가 있다.  (dirty 기반 부분 업로드는 실측 후 필요하면.) */
    glBindTexture(GL_TEXTURE_2D, h->tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, (GLint)src->stride);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)uw, (GLsizei)uh,
                    GL_RGBA, GL_UNSIGNED_BYTE, src->pixels);
    if (gl_postfx_verify_enabled()) {
        GLenum e = glGetError();
        if (e != GL_NO_ERROR)
            serial_printf("[glfx] texsubimage err=0x%x (%ux%u stride=%u tex=%ux%u)\n",
                          (UINT64)e, (UINT64)uw, (UINT64)uh,
                          (UINT64)src->stride, (UINT64)h->tex_w, (UINT64)h->tex_h);
    }
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    draw_common(h, h->tex, uw, uh, 0, 0, uw, uh, FALSE, FALSE, NULL, fbw, fbh, off_x, off_y, dw, dh, TRUE);
}

/* §v3d — the common half: sample the (uw x uh) picture at (ox, oy) of the (tw x th) texture `tex` into the dst rect.
 * `track_filter` = the head's own texture (its filter state is cached); an external texture sets it every time. */
static void draw_common(gl_head_t *h, GLuint tex, UINT32 uw, UINT32 uh, UINT32 ox, UINT32 oy, UINT32 tw, UINT32 th,
                        BOOLEAN swap, BOOLEAN flip, const ext_cursor_t *cur, UINT32 fbw, UINT32 fbh,
                        UINT32 off_x, UINT32 off_y, UINT32 dw, UINT32 dh, BOOLEAN track_filter)
{
    /* CPU 경로가 어느 인너 루프를 타는지 그대로 따라간다.  postfx_blit 은
     * mode == INTEGER 라도 배율이 0 으로 붕괴하면 (게스트가 디스플레이보다
     * 큼 → dst rect 가 FIT 으로 폴백) source-driven 복제를 포기하고
     * dst-driven 경로로 떨어진다.  그 분기까지 맞춰야 폴백 상황에서
     * 화면이 갈라지지 않는다. */
    BOOLEAN integer_path = scale_geom_whole(uw, uh, dw, dh) >= 1;   /* §whole-scale — Fit · Stretch 도 정확히 n 배면 */

    /* AA 는 비정수 배율에서만 의미가 있다 — 정수 배율은 CPU 경로도 항상
     * 하드 nearest (setup_cfg.h 의 aa_enabled 주석). */
    BOOLEAN use_linear = h->aa && !integer_path;
    GLint filter = use_linear ? GL_LINEAR : GL_NEAREST;
    glBindTexture(GL_TEXTURE_2D, tex);
    if (!track_filter || filter != h->last_filter) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        if (track_filter) h->last_filter = filter;
    }

    /* dst rect 바깥 (레터박스) 은 검정.  CPU 경로는 정책이 바뀐 프레임에만
     * 직전 rect 를 와이프하는 정교한 최소 클리어를 하지만, GPU 에서는 전체
     * 클리어가 사실상 공짜라 그 상태 기계를 들고 올 이유가 없다. */
    glViewport(0, 0, (GLsizei)fbw, (GLsizei)fbh);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    /* dst rect 를 viewport 로 — 셰이더는 gl_FragCoord (창 절대좌표) 로
     * 샘플 위치와 CRT 위상을 계산하므로 정점 쪽 계산이 필요 없다.
     * GL 의 y 는 아래에서 위 → off_y 를 뒤집는다. */
    glViewport((GLint)off_x, (GLint)(fbh - off_y - dh),
               (GLsizei)dw, (GLsizei)dh);

    glUseProgram(prog);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    glUniform1i(u_tex, 0);
    glUniform1i(u_swap, swap ? 1 : 0);
    glUniform1i(u_flip, flip ? 1 : 0);
    glUniform2f(u_tex_off, (float)ox, (float)oy);
    glUniform2f(u_tex_size, (float)tw, (float)th);
    glUniform1i(u_cur_on, 0);
    if (cur && cur->on && cur_tex) {
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, cur_tex);
        glUniform1i(u_cur, 1);
        glUniform1i(u_cur_on, 1);
        glUniform2f(u_cur_org, (float)(cur->x - (INT32)cur->hx), (float)(cur->y - (INT32)cur->hy));
        glActiveTexture(GL_TEXTURE0);
    }
    glUniform2f(u_dst_origin, (float)off_x, (float)off_y);
    glUniform2f(u_dst_size,   (float)dw,    (float)dh);
    glUniform2f(u_src_size,   (float)uw,    (float)uh);
    glUniform1f(u_fbh,        (float)fbh);
    /* 반텍셀 보정은 *dst-driven NEAREST* 전용이다.  CPU 의 그 경로는
     * bilinear LUT 의 정수부 floor((dx+0.5)*uw/dw - 0.5) 를 쓰는 반면
     * GL 의 NEAREST 는 floor(t) 라, t 에 -0.5 를 미리 태워야 같은 텍셀을
     * 고른다.  정수 배율 (source-driven 복제) 과 bilinear 는 보정 없이
     * 이미 일치하므로 여기에 -0.5 를 먹이면 화면이 1 px 밀린다. */
    glUniform1f(u_nearest_bias,
                (integer_path || use_linear) ? 0.0f : -0.5f);
    glUniform1i(u_crt, h->crt ? 1 : 0);
    glUniform3fv(u_crt_mul, 6, &h->crt_mul[0][0]);

    glBindVertexArray(vao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

/* ---- CPU/GPU 동등성 오라클 ------------------------------------------ */

/* POSTFX_VERIFY=1[,<접두사>] — 접두사가 있으면 첫 불일치 프레임을 PPM 으로. */
static const char *verify_dump_prefix;

BOOLEAN gl_postfx_verify_enabled(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *e = getenv("POSTFX_VERIFY");
        cached = (e && *e && *e != '0') ? 1 : 0;
        const char *c = e ? strchr(e, ',') : NULL;
        if (cached && c && c[1]) verify_dump_prefix = c + 1;
    }
    return cached ? TRUE : FALSE;
}

void gl_postfx_verify(const surface_t *src,
                      const UINT32 *cpu_fb, UINT32 stride,
                      UINT32 fbw, UINT32 fbh)
{
    if (!built || !cpu_fb || !fbw || !fbh) return;

    static UINT8 *rb;            /* readback 버퍼 (RGBA, GL 순서 = 아래→위) */
    static UINT32 rb_w, rb_h;
    if (!rb || rb_w != fbw || rb_h != fbh) {
        free(rb);
        rb = malloc((size_t)fbw * fbh * 4);
        if (!rb) return;
        rb_w = fbw; rb_h = fbh;
    }

    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(0, 0, (GLsizei)fbw, (GLsizei)fbh,
                 GL_RGBA, GL_UNSIGNED_BYTE, rb);

    UINT64 diff_px = 0, diff_gt1 = 0;
    UINT32 max_d = 0, first_x = 0, first_y = 0;
    BOOLEAN have_first = FALSE;

    for (UINT32 y = 0; y < fbh; y++) {
        /* GL 은 아래에서 위로 읽어온다 — fb 의 위에서 센 행으로 되돌린다. */
        const UINT8 *grow = rb + (size_t)(fbh - 1 - y) * fbw * 4;
        const UINT32 *crow = cpu_fb + (size_t)y * stride;
        for (UINT32 x = 0; x < fbw; x++) {
            UINT32 c = crow[x];
            UINT32 cr = (c >> 16) & 0xFF, cg = (c >> 8) & 0xFF, cb = c & 0xFF;
            UINT32 gr = grow[x * 4 + 0], gg = grow[x * 4 + 1], gb = grow[x * 4 + 2];

            UINT32 dr = (cr > gr) ? cr - gr : gr - cr;
            UINT32 dg = (cg > gg) ? cg - gg : gg - cg;
            UINT32 db = (cb > gb) ? cb - gb : gb - cb;
            UINT32 d = dr; if (dg > d) d = dg; if (db > d) d = db;

            if (d) {
                diff_px++;
                if (d > 1) diff_gt1++;
                if (d > max_d) max_d = d;
                if (!have_first) { first_x = x; first_y = y; have_first = TRUE; }
            }
        }
    }

    /* POSTFX_VERIFY=1,<접두사> 면 첫 불일치 프레임의 두 버퍼를
     * PPM 으로 떨군다 — 숫자만으로는 어긋난 "모양" (반픽셀 시프트인지,
     * 채널 뒤바뀜인지, 위상 문제인지) 을 알 수 없다. */
    if (diff_px) {
        static BOOLEAN dumped;
        const char *pfx = verify_dump_prefix;
        if (pfx && !dumped) {
            dumped = TRUE;
            char path[512];
            for (int which = 0; which < 3; which++) {
                int n = 0;
                while (pfx[n] && n < 480) { path[n] = pfx[n]; n++; }
                const char *suf = (which == 0) ? "-cpu.ppm"
                               : (which == 1) ? "-gpu.ppm" : "-src.ppm";
                for (int k = 0; suf[k]; k++) path[n++] = suf[k];
                path[n] = 0;
                FILE *f = fopen(path, "wb");
                if (!f) continue;
                UINT32 pw = (which == 2 && src) ? src->used.w : fbw;
                UINT32 ph = (which == 2 && src) ? src->used.h : fbh;
                fprintf(f, "P6\n%u %u\n255\n", pw, ph);
                for (UINT32 y = 0; y < ph; y++) {
                    for (UINT32 x = 0; x < pw; x++) {
                        UINT8 rgb[3];
                        if (which == 2) {
                            UINT32 c = src->pixels[(size_t)y * src->stride + x];
                            rgb[0] = (c >> 16) & 0xFF;
                            rgb[1] = (c >> 8) & 0xFF;
                            rgb[2] = c & 0xFF;
                        } else if (which == 1) {
                            const UINT8 *g = rb + (size_t)(fbh - 1 - y) * fbw * 4 + x * 4;
                            rgb[0] = g[0]; rgb[1] = g[1]; rgb[2] = g[2];
                        } else {
                            UINT32 c = cpu_fb[(size_t)y * stride + x];
                            rgb[0] = (c >> 16) & 0xFF;
                            rgb[1] = (c >> 8) & 0xFF;
                            rgb[2] = c & 0xFF;
                        }
                        fwrite(rgb, 1, 3, f);
                    }
                }
                fclose(f);
            }
            serial_printf("[glfx] verify dumped %a-{cpu,gpu,src}.ppm\n", pfx);
        }
    }

    /* 주기적으로 현재 수치를 찍는다.  "나빠질 때만" 찍으면 값이 단조
     * 증가하는 것처럼 보여 수렴 여부를 알 수 없다 (실제로 그 함정에
     * 빠졌다) — 매번 같은 간격으로 현재 상태를 내야 추세가 읽힌다. */
    static UINT64 frame;
    if ((frame++ % 60) == 0 || (diff_px && frame < 6)) {
        serial_printf("[glfx] verify f=%u fb=%ux%u diff=%u px (>1LSB: %u) "
                      "max_delta=%u first=(%u,%u) | mode=%u aa=%u crt=%u "
                      "used=%ux%u\n",
                      frame, (UINT64)fbw, (UINT64)fbh, diff_px, diff_gt1,
                      (UINT64)max_d, (UINT64)first_x, (UINT64)first_y,
                      (UINT64)g_head[0].mode, (UINT64)g_head[0].aa, (UINT64)g_head[0].crt,
                      (UINT64)(src ? src->used.w : 0),
                      (UINT64)(src ? src->used.h : 0));
    }
}

void gl_postfx_dump_geometry(const surface_t *src, UINT32 fbw, UINT32 fbh)
{
    UINT32 uw = src ? src->used.w : 0;
    UINT32 uh = src ? src->used.h : 0;
    UINT32 off_x = 0, off_y = 0, dw = 0, dh = 0;
    if (uw && uh)
        scale_geom_dst_rect(g_head[0].mode, g_head[0].cap, uw, uh, fbw, fbh,
                            &off_x, &off_y, &dw, &dh);
    UINT32 scale = scale_geom_whole(uw, uh, dw, dh);

    serial_printf("[geom] F glfx mode=%u cap=%u aa=%u crt=%u scan_dim=%u mask_dim=%u "
                  "| used=%ux%u fb=%ux%u -> off(%u,%u) dst=%ux%u int_scale=%u\n",
                  (UINT64)g_head[0].mode, (UINT64)g_head[0].cap, (UINT64)g_head[0].aa,
                  (UINT64)g_head[0].crt, (UINT64)g_head[0].scan_dim, (UINT64)g_head[0].mask_dim,
                  (UINT64)uw, (UINT64)uh, (UINT64)fbw, (UINT64)fbh,
                  (UINT64)off_x, (UINT64)off_y, (UINT64)dw, (UINT64)dh,
                  (UINT64)scale);
}
