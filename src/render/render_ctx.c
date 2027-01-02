/*
 * render_ctx.c — guest_surface / hypervisor_surface / composite_surface owner +
 * init.  Allocates the offscreen 32bpp pixel buffers (host malloc) and zero-inits
 * the surface_t metadata.  render_ctx_init() must run before guest_machine_init()
 * — the VGA model (vga_device.c) pre-renders into guest_surface in its init.
 */

#include "tools/hist.h"
#include "tools/evpoint.h"   /* video.mode (DESIGN-MACRO §5.3) */
#include "tools/macro.h"     /* macro_frame_published */
#include "render/render_ctx.h"
#include "render/disp_t.h"
#include "tools/serial.h"
#include <stdlib.h>
#include <string.h>
#include "tools/tsc.h"

surface_t guest_surface;
surface_t hypervisor_surface;
surface_t composite_surface;

/* Published-frame buffers — see render_ctx.h §swap.  THREE full-size pixel
 * buffers in one pool, plus a descriptor per slot and the atomically-advanced
 * published index.  pub_valid stays 0 until the first publish so early presents
 * fall back to guest_surface.
 *
 * copy mode (PRESENT_SWAP=0, 옛 동작): 캔버스는 슬롯 0 에 고정되고 게시는
 *   슬롯 1↔2 로 memcpy — 예전의 guest_surface + guest_pub[2] 와 같은 배치다.
 * swap mode (기본): 세 슬롯을 회전한다.  guest_surface.pixels 가 그리기 슬롯을
 *   가리키고, 게시는 그 포인터를 넘기는 것으로 끝난다. */
#define GPOOL_N 3
static UINT32   *gpool[GPOOL_N];
static surface_t gdesc[GPOOL_N];        /* 슬롯별 published 디스크립터 */
static volatile int guest_pub_idx = -1; /* presenter 가 읽어야 할 슬롯 */
static volatile int guest_pub_valid;
static volatile int guest_read_slot = -1;  /* presenter 가 잡고 있는 슬롯 */
static int          guest_draw_slot;       /* 발행자 로컬 — 지금 그리는 슬롯 */
static BOOLEAN      guest_need_rotate;     /* 직전 프레임을 게시했다 */
static int          guest_swap_mode = -1;  /* -1 = 미해석 */

BOOLEAN guest_present_swap_mode(void)
{
    if (guest_swap_mode < 0) {
        const char *e = getenv("PRESENT_SWAP");
        guest_swap_mode = (e && *e) ? (atoi(e) != 0) : 1;
        serial_printf("  [render_ctx] publish mode = %s\n",
                      guest_swap_mode ? "SWAP (buffer handoff)" : "COPY (memcpy)");
    }
    return guest_swap_mode ? TRUE : FALSE;
}

#if DEBUG_VGA_TEXT_INVARIANT
surface_t shadow_guest_surface;
#endif

static EFI_STATUS alloc_surface(surface_t *s, UINT32 w, UINT32 h, const char *label)
{
    s->pixels = calloc((size_t)w * h, sizeof(UINT32));   /* zero-filled */
    if (!s->pixels) {
        serial_printf("  [render_ctx] %s allocation failed\n", label);
        return EFI_OUT_OF_RESOURCES;
    }
    /* §prefault — calloc of this size is a fresh mapping whose pages appear on
     * first touch, as page faults that allocate them: measured 100-300 µs each
     * (do_anonymous_page → rmqueue_bulk, 2026-11-04), taken by whichever render
     * pass first draws into that part of the surface.  Touch every page now, at
     * init.  A volatile store a page: a zero memset after calloc is dead to the
     * compiler and can be dropped. */
    {   volatile UINT8 *b = (volatile UINT8 *)s->pixels;
        const size_t n = (size_t)w * h * sizeof(UINT32);
        for (size_t i = 0; i < n; i += 4096u) b[i] = 0; }
    s->w = w; s->h = h; s->stride = w;
    /* used/dirty already zero (surfaces are zero-init globals). */
    serial_printf("  [render_ctx] %s %dx%dx32bpp allocated (%d KB)\n",
                  label, (INT64)w, (INT64)h,
                  (INT64)((UINTN)w * h * sizeof(UINT32) / 1024));
    return EFI_SUCCESS;
}

EFI_STATUS render_ctx_init(void)
{
    EFI_STATUS s1 = alloc_surface(&guest_surface,
                                  GUEST_SURFACE_W, GUEST_SURFACE_H, "guest_surface");
#if VGA_CARD_IDX == 0
    EFI_STATUS s2 = alloc_surface(&hypervisor_surface,
                                  HYPERVISOR_SURFACE_W, HYPERVISOR_SURFACE_H, "hypervisor_surface");
    EFI_STATUS s3 = alloc_surface(&composite_surface,
                                  COMPOSITE_SURFACE_W, COMPOSITE_SURFACE_H, "composite_surface");
#else
    /* §dual-head — this copy is card 1's (vmm.mk vga1.o): only its guest surface and
     * publish pool; the UI and composite surfaces are the host's, there is one. */
    EFI_STATUS s2 = EFI_SUCCESS, s3 = EFI_SUCCESS;
#endif
    if (EFI_ERROR(s1)) return s1;
    if (EFI_ERROR(s2)) return s2;
    if (EFI_ERROR(s3)) return s3;
#if DEBUG_VGA_TEXT_INVARIANT
    EFI_STATUS s4 = alloc_surface(&shadow_guest_surface,
                                  GUEST_SURFACE_W, GUEST_SURFACE_H, "shadow_guest_surface");
    if (EFI_ERROR(s4)) return s4;
#endif
    /* 게시 풀.  슬롯 0 = guest_surface 가 처음 잡고 있는 버퍼 (copy 모드에서는
     * 영원히 캔버스), 1·2 = 예전의 guest_pub[0]/[1]. */
    surface_t pool1, pool2;
    EFI_STATUS sp0 = alloc_surface(&pool1,
                                   GUEST_SURFACE_W, GUEST_SURFACE_H, "guest_pub0");
    EFI_STATUS sp1 = alloc_surface(&pool2,
                                   GUEST_SURFACE_W, GUEST_SURFACE_H, "guest_pub1");
    if (EFI_ERROR(sp0)) return sp0;
    if (EFI_ERROR(sp1)) return sp1;
    gpool[0] = guest_surface.pixels;
    gpool[1] = pool1.pixels;
    gpool[2] = pool2.pixels;
    guest_draw_slot = 0;
    (void)guest_present_swap_mode();   /* 노브를 여기서 한 번 해석 + 기록 */
    return EFI_SUCCESS;
}

static EFI_STATUS grow_surface(surface_t *s, UINT32 w, UINT32 h, const char *label)
{
    if (s->w >= w && s->h >= h) return EFI_SUCCESS;
    surface_t n;
    memset(&n, 0, sizeof n);
    EFI_STATUS st = alloc_surface(&n, w > s->w ? w : s->w, h > s->h ? h : s->h, label);
    if (EFI_ERROR(st)) return st;
    free(s->pixels);
    *s = n;
    return EFI_SUCCESS;
}

EFI_STATUS render_ctx_grow_ui(UINT32 w, UINT32 h)
{
    EFI_STATUS st = grow_surface(&hypervisor_surface, w, h, "hypervisor_surface (grown)");
    if (!EFI_ERROR(st)) st = grow_surface(&composite_surface, w, h, "composite_surface (grown)");
    return st;
}

/* §swap-poison (PRESENT_POISON) — 스왑의 유일한 전제는 «이번 프레임이 used 를
 * 전량 덮는다» 이고, 렌더러의 dirty 마킹은 그 «선언» 일 뿐 증명이 아니다.  그래서
 * 새로 잡은 버퍼를 눈에 띄는 색으로 칠해 둔다: 화면에 이 색이 보이면 그 픽셀은
 * 아무도 쓰지 않은 것이다 (copy 모드에서는 직전 프레임 값이 남아 조용히 맞아
 * 보인다 — 그게 이 대조가 필요한 이유다).
 *
 *   =1  렌더 «전» 에 칠한다 — 음성 대조.  화면이 깨끗해야 정상.
 *   =2  렌더 «뒤» 에 칠한다 — 양성 대조(이빨 확인).  화면이 전부 마젠타여야
 *       한다.  =1 이 조용한 게 «덮었다» 인지 «칠하지도 못했다» 인지는 이걸로만
 *       갈린다 (계측의 침묵은 부재의 증거가 아니다).
 *
 * 기본 꺼짐.  켜면 매 프레임 전면을 칠하므로 진단용으로만 쓴다. */
#define POISON_PIXEL 0x00FF00FFu
static int swap_poison(void)
{
    static int lvl = -1;
    if (lvl < 0) {
        const char *e = getenv("PRESENT_POISON");
        lvl = (e && *e) ? atoi(e) : 0;
        if (lvl) serial_printf("  [render_ctx] swap poison level %d\n", (UINT64)lvl);
    }
    return lvl;
}

static void poison_fill(void)
{
    if (!guest_surface.pixels) return;
    UINT32 n = guest_surface.stride * guest_surface.h;
    for (UINT32 i = 0; i < n; i++) guest_surface.pixels[i] = POISON_PIXEL;
}

/* poison=1 의 판정을 «스크린샷 한 장» 이 아니라 «매 프레임» 으로.  화면을 찍어
 * 보는 방식은 표본 시점에 걸린다 — 짧게 지나가는 그래픽 국면은 그냥 놓친다.
 * 게시 직전에 used 를 훑으면 어떤 시나리오든 지나간 모든 프레임이 표본이 된다.
 * 남은 poison 픽셀 = 이번 프레임이 덮지 않은 자리 = 스왑이 성립하지 않는 경로. */
static void poison_audit(void)
{
    static UINT32 reported;
    UINT32 x0 = guest_surface.used.x, y0 = guest_surface.used.y;
    UINT32 w  = guest_surface.used.w, h  = guest_surface.used.h;
    if (!w || !h) return;

    UINT32 n = 0, fx = 0, fy = 0;
    for (UINT32 y = 0; y < h; y++) {
        const UINT32 *row = guest_surface.pixels
                          + (UINTN)(y0 + y) * guest_surface.stride + x0;
        for (UINT32 x = 0; x < w; x++) {
            if (row[x] == POISON_PIXEL) {
                if (!n) { fx = x; fy = y; }
                n++;
            }
        }
    }
    if (n && reported < 16) {
        reported++;
        serial_printf("[swap-poison] UNCOVERED %d px in used %dx%d "
                      "(first %d,%d) — 이 렌더 경로는 전량 기록이 아니다\n",
                      (UINT64)n, (UINT64)w, (UINT64)h, (UINT64)fx, (UINT64)fy);
    }
}

/* §swap — 그릴 버퍼 확보.  vga_render 진입점에서, 아직 아무것도 그리기 전에
 * (특히 `inner` 파생 전에) 부른다.  직전 프레임이 게시되지 않았으면 (그린 게
 * 없었으면) 같은 슬롯에 계속 그린다 — 회전할 이유가 없고, 회전하면 그 슬롯의
 * 몇 프레임 전 내용이 살아난다. */
void guest_present_rotate(void)
{
    if (!guest_present_swap_mode() || !guest_need_rotate) return;
    if (!gpool[0]) return;

    int pub  = __atomic_load_n(&guest_pub_idx, __ATOMIC_ACQUIRE);
    int rd   = __atomic_load_n(&guest_read_slot, __ATOMIC_ACQUIRE);
    for (int i = 0; i < GPOOL_N; i++) {
        if (i != pub && i != rd) { guest_draw_slot = i; break; }
    }
    guest_surface.pixels = gpool[guest_draw_slot];
    guest_need_rotate = FALSE;

    if (swap_poison() == 1) poison_fill();
}

/* 슬롯 디스크립터를 지금 프레임의 메타데이터로 채운다 (픽셀 포인터 제외).
 * seq / dirty_prev 의 근거는 surface.h 의 필드 주석 참조 — 둘 다 발행자
 * 로컬 상태에서만 파생되므로 소비자와의 새 공유-쓰기 지점은 없다. */
static void fill_desc(surface_t *dst, UINT32 *pixels)
{
    static UINT32 pub_seq;
    static rect_t prev_delta;

    dst->pixels = pixels;
    dst->w      = guest_surface.w;
    dst->h      = guest_surface.h;
    dst->stride = guest_surface.stride;
    dst->used   = guest_surface.used;
    dst->dirty  = guest_surface.dirty;

    if (++pub_seq == 0) ++pub_seq;      /* 0 은 "publish 아님" 센티널 */
    dst->seq        = pub_seq;
    dst->dirty_prev = prev_delta;
    prev_delta      = guest_surface.dirty;
    disp_t_publish(dst);                /* §disp-t — the guest's first picture after the take-over */
}

/* Publish the just-completed guest_surface frame.  Called at the end of
 * vga_render (holding no compositor-visible lock).
 *
 * drew = 이번 프레임에 렌더러가 실제로 그렸는가.  FALSE 면 게시하지 않는다 —
 * ★swap 모드에서 이건 안전 조건이다.  안 그린 프레임의 그리기 버퍼에는 몇
 * 프레임 전 이미지가 들어 있고, 그걸 게시하면 화면이 과거로 돌아간다.  덤으로
 * copy 모드가 매 프레임 presenter 를 깨우던 것(정지 텍스트 화면에서도 seq 가
 * 올라 compose→postfx(0픽셀)→flush 까지 갔다)이 사라진다.
 *
 * ★"그렸나" 를 guest_surface.dirty 로 판정하면 안 된다: ui.c 가 다른 스레드에서
 * 전체 dirty 를 찍는 경로가 있어(레이어 이탈 시 강제 재도색) 렌더러가 아무것도
 * 안 그린 프레임에서도 dirty 가 비어 있지 않을 수 있다.  판정은 호출자가 자기
 * 렌더 결과(inner.dirty)로 한다. */
/* §mouse-phase (MOUSE_LAT) — a cursor the guest draws itself never touches the
 * HW cursor registers, so follow it in the frames: the rows that changed since
 * the last published frame.  When only the cursor moves that span is the old
 * and the new cursor; its middle goes to the same reversal detector the HW
 * cursor feeds.  A span taller than MPH_SPAN_MAX is something else moving and
 * is skipped. */
#define MPH_SPAN_MAX 160u
static void mouse_phase_frame(void)
{
    static int on = -1;
    static UINT32 *prev; static UINT32 pw, ph;
    if (on < 0) on = getenv("MOUSE_LAT") != NULL;
    if (!on) return;
    extern UINT64 g_mph_hwc_last;           /* i8042.c — last HW cursor y write */
    if (g_mph_hwc_last && tsc_now() - g_mph_hwc_last < 1000000ull * tsc_per_us) return;
    UINT32 w = guest_surface.used.w, h = guest_surface.used.h;
    if (!w || !h) return;
    if (w != pw || h != ph) { free(prev); prev = malloc((size_t)w * h * 4); pw = w; ph = h;
                              if (!prev) { pw = ph = 0; return; }
                              for (UINT32 y = 0; y < h; y++) memcpy(prev + (size_t)y * w, guest_surface.pixels + (size_t)y * guest_surface.stride, (size_t)w * 4);
                              return; }
    UINT32 y0 = h, y1 = 0;
    extern UINT32 g_mph_chg;
    for (UINT32 y = 0; y < h; y++) {
        const UINT32 *row = guest_surface.pixels + (size_t)y * guest_surface.stride;
        UINT32 *pr = prev + (size_t)y * w;
        if (memcmp(row, pr, (size_t)w * 4)) { if (y < y0) y0 = y; y1 = y; memcpy(pr, row, (size_t)w * 4); }
    }
    if (y0 <= y1) g_mph_chg++;
    if (y0 > y1 || y1 - y0 > MPH_SPAN_MAX) return;
    extern void mouse_phase_guest_sw(INT32 y);
    { extern INT32 g_mph_draw_y; g_mph_draw_y = (INT32)((y0 + y1) / 2); }
    mouse_phase_guest_sw((INT32)((y0 + y1) / 2));
}

void guest_present_publish(BOOLEAN drew)
{
    if (!guest_surface.pixels) return;

    {   /* §mac-events video.mode — the size is followed always (two compares), told only when a macro watches */
        static UINT32 lw, lh;
        const UINT32 w = guest_surface.used.w, h = guest_surface.used.h;
        if ((w != lw || h != lh) && w && h) {
            const BOOLEAN first = !lw;
            lw = w; lh = h;
            hist_ev(HIST_VIDEO, w, h, 0, 0);
            if (!first && evp_on(EVP_VIDEO_MODE)) evp_fire(EVP_VIDEO_MODE, w, h, 0, NULL);
        }
    }

    if (guest_present_swap_mode()) {
        if (!drew) return;              /* 게시도 회전도 없음 */
        if (swap_poison() == 2) poison_fill();   /* 양성 대조 — 화면이 마젠타여야 */
        if (swap_poison() == 1) poison_audit();  /* 음성 대조 — 프레임마다 판정 */
        fill_desc(&gdesc[guest_draw_slot], guest_surface.pixels);
        { extern void mouse_lat_note_publish(UINT32); mouse_lat_note_publish(gdesc[guest_draw_slot].seq); }
        mouse_phase_frame();            /* §mouse-phase — software cursors */
        { extern void mouse_phase_pub(UINT32); mouse_phase_pub(gdesc[guest_draw_slot].seq); }   /* §mouse-scr */
        __atomic_store_n(&guest_pub_idx, guest_draw_slot, __ATOMIC_RELEASE);
        __atomic_store_n(&guest_pub_valid, 1, __ATOMIC_RELEASE);
        guest_need_rotate = TRUE;       /* 다음 렌더는 새 슬롯에서 */
        macro_frame_published();

        guest_surface.dirty.x = 0;
        guest_surface.dirty.y = 0;
        guest_surface.dirty.w = 0;
        guest_surface.dirty.h = 0;
        return;
    }

    /* ---- copy 모드 (PRESENT_SWAP=0) — 옛 동작 그대로 ---------------- */
    int cur  = __atomic_load_n(&guest_pub_idx, __ATOMIC_RELAXED);
    int back = (cur == 1) ? 2 : 1;      /* 슬롯 0 은 캔버스 고정 */
    UINT32 *dstpix = gpool[back];

    /* Copy only the used region (rows 0..used.h), so the descriptor's
     * (used.x, used.y) still index the same pixels.  used.y is 0 for every mode
     * today, but honour it rather than assume.
     *
     * §publish-cost (DESIGN-GUEST-TIMER §1.7-6) — 게시를 **격자에 둘 수 있을
     * 만큼 싸게** 만드는 것이 P4 의 성립 조건이다.  이 복사가 예전에는 전폭
     * (stride=1600)을 **스칼라 u32 루프**로 훑었다.  실측(이 박스, 50 회 평균):
     *
     *     모드            스칼라·전폭   memcpy·전폭   memcpy·used 폭
     *     13h 320x200        316 us        108 us        9.8 us
     *     640x400 text       357           165            58
     *     1024x768          1052           767           758
     *
     * 소비자(compositor)는 `used` 사각형만 읽으므로 그 밖을 복사할 이유가 없다.
     * ★단 «이 버퍼에 지난번 복사한 범위» 를 벗어나면 그 밖은 두 프레임 전 내용
     * 이므로, 범위가 넓어지는 첫 게시(모드 전환 등)는 전폭으로 한 번 덮는다.
     *
     * ★이 표가 swap 모드의 존재 이유다 — 마지막 칸이 0 이 된다. */
    UINT32 rows = guest_surface.used.y + guest_surface.used.h;
    if (rows > guest_surface.h) rows = guest_surface.h;
    if (dstpix) {
        UINT32 x0 = guest_surface.used.x;
        UINT32 w  = guest_surface.used.w;
        if (x0 + w > guest_surface.stride) { x0 = 0; w = guest_surface.stride; }
        /* 이 버퍼(back)가 지난번 덮은 범위.  넓어졌으면 전폭으로 한 번. */
        static UINT32 cov_x[GPOOL_N], cov_w[GPOOL_N], cov_rows[GPOOL_N];
        if (w == 0 || x0 < cov_x[back] || x0 + w > cov_x[back] + cov_w[back] ||
            rows > cov_rows[back]) {
            x0 = 0; w = guest_surface.stride;
        }
        cov_x[back] = x0; cov_w[back] = w; cov_rows[back] = rows;

        for (UINT32 y = 0; y < rows; y++) {
            const UINT32 *src = guest_surface.pixels + (UINTN)y * guest_surface.stride + x0;
            UINT32       *dp  = dstpix                + (UINTN)y * guest_surface.stride + x0;
            __builtin_memcpy(dp, src, (UINTN)w * sizeof(UINT32));
        }
    }
    fill_desc(&gdesc[back], dstpix);

    /* Consume guest_surface.dirty here (it accumulates via rect_union until
     * reset).  The compositor used to be the consumer, but it now receives the
     * PUBLISHED copy, so if we did not reset here guest_surface.dirty would
     * grow to full-screen and every publish would force a whole-frame fb
     * upload.  Safe against vga_render's own marks: those all precede this call
     * within the same vga_render invocation.  The cross-thread ui.c mark has
     * the same tiny lost-mark window it had against the old fenced reset — no
     * regression — and is covered by the compositor's full-region blit plus
     * force_full on layer transitions. */
    guest_surface.dirty.x = 0;
    guest_surface.dirty.y = 0;
    guest_surface.dirty.w = 0;
    guest_surface.dirty.h = 0;

    __atomic_store_n(&guest_pub_idx, back, __ATOMIC_RELEASE);
    __atomic_store_n(&guest_pub_valid, 1, __ATOMIC_RELEASE);
    macro_frame_published();
}

/* 게이트 전용 — 슬롯을 잡지 않고 "새 프레임이 있나" 만 묻는다.  presenter 는
 * 1 kHz 로 깨어나므로 대부분의 호출이 여기서 끝난다. */
UINT32 guest_present_seq(void)
{
    if (!__atomic_load_n(&guest_pub_valid, __ATOMIC_ACQUIRE)) return 0;
    int idx = __atomic_load_n(&guest_pub_idx, __ATOMIC_ACQUIRE);
    return gdesc[idx].seq;
}

/* Presenter's snapshot of the current published frame.  Acquire-load pairs
 * with the release-store in publish so the returned descriptor's pixels are
 * fully written.  Falls back to guest_surface before the first publish.
 *
 * ★swap 모드에서는 픽셀을 «빌려» 온다 — 반환된 디스크립터가 가리키는 버퍼는
 * guest_present_release() 를 부르기 전까지 발행자가 다시 잡지 않는다.  잡은
 * 슬롯을 알린 뒤 pub_idx 를 다시 읽는 이유: 알리기 «직전» 에 발행자가 그 슬롯을
 * 그리기용으로 골랐을 수 있고, 그 창은 pub_idx 가 움직인 것으로만 드러난다.
 * 그때는 새 게시본으로 다시 잡는다 (버퍼가 셋이라 항상 하나는 비어 있다). */
surface_t guest_present_current(void)
{
    if (!__atomic_load_n(&guest_pub_valid, __ATOMIC_ACQUIRE))
        return guest_surface;

    int idx;
    for (int spin = 0; ; spin++) {
        idx = __atomic_load_n(&guest_pub_idx, __ATOMIC_ACQUIRE);
        __atomic_store_n(&guest_read_slot, idx, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&guest_pub_idx, __ATOMIC_ACQUIRE) == idx) break;
        if (spin >= 8) break;   /* 발행자가 폭주 중 — 최신 것으로 진행 */
    }
    return gdesc[idx];
}

surface_t guest_present_peek(UINT32 *seq_out)
{
    if (!__atomic_load_n(&guest_pub_valid, __ATOMIC_ACQUIRE)) {
        if (seq_out) *seq_out = 0;
        return guest_surface;
    }
    int idx = __atomic_load_n(&guest_pub_idx, __ATOMIC_ACQUIRE);
    if (seq_out) *seq_out = gdesc[idx].seq;
    return gdesc[idx];
}

/* presenter 가 published 프레임 사용을 마쳤다.  ★이걸 빼먹으면 발행자가 그
 * 슬롯을 영원히 피해 3버퍼가 2버퍼로 줄어든다 (동작은 하되 회전이 좁아진다). */
void guest_present_release(void)
{
    __atomic_store_n(&guest_read_slot, -1, __ATOMIC_RELEASE);
}

/* Diagnostic: count non-zero pixels in guest_surface's used region — proves the
 * VGA model actually rendered the guest's screen into guest_surface. */
UINT64 guest_surface_nonzero(void)
{
    if (!guest_surface.pixels) return 0;
    UINT64 n = 0;
    UINT32 w = guest_surface.used.w ? guest_surface.used.w : guest_surface.w;
    UINT32 h = guest_surface.used.h ? guest_surface.used.h : guest_surface.h;
    for (UINT32 y = 0; y < h; y++)
        for (UINT32 x = 0; x < w; x++)
            if (guest_surface.pixels[(UINT64)y * guest_surface.stride + x] & 0xFFFFFF) n++;
    return n;
}
