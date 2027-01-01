/*
 * vbe_render.c — VBE high-resolution mode renderer.
 *
 * 1:1 RGB888 surface 에 렌더. integer scale / center / R-B swap 은
 * postfx 가 담당하므로 여기서는 게스트 픽셀을 (0,0) 부터 그대로 저장.
 *
 * 32bpp 경로는 거의 memcpy (소스 BGRX → dst RGB888).
 *
 * Translated from Bochs vga.cc update() VBE rendering paths.
 */

#include <stdlib.h>
#include <stdint.h>
#include <emmintrin.h>        /* §nt-row */
#include "tools/debug/debug_printf.h"   /* DBG_CLS_OVL */
#include "guest/vga/vga_state.h"
BOOLEAN vga_card_is_vmsvga(void);   /* vga_device.c — §x3 */
#include "guest/vga/vmsvga.h"
#include "guest/virtio/virtio_gpu.h"
#include "guest/vga/render.h"
#include "guest/vga/vga_raster.h"   /* §edge-latch */
#include "render/surface.h"
#include "render/render_ctx.h"   /* guest_surface — geom dump */
#include "render/fb.h"           /* fb.* — geom dump group E core */
#include "guest/pic/pic.h"      /* pic_debug_tick — shared trace timeline */
#include "tools/serial.h"        /* serial_printf — geom dump */
#include "vm.h"                   /* guest_pages[] — actual A0000 window mapping */
#include "guest/vga/cirrus_gd54xx.h"  /* cirrus_engine_mapped — §layout-SSOT */
#include "guest/vga/vga_device.h"     /* vga_card_is_s3 — §accdbg gate */
#include "guest/vga/s3_accel.h"       /* s3_accel_dbg_dump — §accdbg */
#include "guest/mmio.h"               /* mmio_region_index — A0000 aperture owner */
#include "guest/cpu/x86/cpu_mode.h"     /* vcpu_cpu — §vbe-dirty */
#include <string.h>

/* ================================================================== */
/* Render 8bpp (indexed color via DAC palette)                         */
/* ================================================================== */

static void render_vbe_8bpp(surface_t *dst, const UINT8 *rows)
{
    UINT32 line_off = vs.line_offset;

    for (UINT32 gy = 0; gy < vs.vbe.yres; gy++) {
        if (rows && !(rows[gy >> 3] & (1u << (gy & 7)))) continue;   /* §vbe-dirty */
        UINT8 *src = vs.memory + vs.vbe.virtual_start + gy * line_off;
        UINT32 *row = dst->pixels + gy * dst->stride;
        const UINT32 *pal = vga_pal256(0u);   /* §pal256 */
        for (UINT32 gx = 0; gx < vs.vbe.xres; gx++)
            row[gx] = pal[src[gx]];
    }
}

/* ================================================================== */
/* Render 15bpp (5-5-5)                                                */
/* ================================================================== */

static void render_vbe_15bpp(surface_t *dst, const UINT8 *rows)
{
    UINT32 line_off = vs.line_offset;

    for (UINT32 gy = 0; gy < vs.vbe.yres; gy++) {
        if (rows && !(rows[gy >> 3] & (1u << (gy & 7)))) continue;   /* §vbe-dirty */
        UINT8 *src = vs.memory + vs.vbe.virtual_start + gy * line_off;
        UINT32 *row = dst->pixels + gy * dst->stride;
        for (UINT32 gx = 0; gx < vs.vbe.xres; gx++) {
            UINT16 val = (UINT16)src[gx * 2] | ((UINT16)src[gx * 2 + 1] << 8);
            UINT32 r = ((val >> 10) & 0x1F) << 3;
            UINT32 g = ((val >> 5)  & 0x1F) << 3;
            UINT32 b = ( val        & 0x1F) << 3;
            row[gx] = (r << 16) | (g << 8) | b;
        }
    }
}

/* ================================================================== */
/* Render 16bpp (5-6-5)                                                */
/* ================================================================== */

static void render_vbe_16bpp(surface_t *dst, const UINT8 *rows)
{
    UINT32 line_off = vs.line_offset;

    for (UINT32 gy = 0; gy < vs.vbe.yres; gy++) {
        if (rows && !(rows[gy >> 3] & (1u << (gy & 7)))) continue;   /* §vbe-dirty */
        UINT8 *src = vs.memory + vs.vbe.virtual_start + gy * line_off;
        UINT32 *row = dst->pixels + gy * dst->stride;
        for (UINT32 gx = 0; gx < vs.vbe.xres; gx++) {
            UINT16 val = (UINT16)src[gx * 2] | ((UINT16)src[gx * 2 + 1] << 8);
            UINT32 r = ((val >> 11) & 0x1F) << 3;
            UINT32 g = ((val >> 5)  & 0x3F) << 2;
            UINT32 b = ( val        & 0x1F) << 3;
            row[gx] = (r << 16) | (g << 8) | b;
        }
    }
}

/* ================================================================== */
/* Render 24bpp                                                        */
/* ================================================================== */

static void render_vbe_24bpp(surface_t *dst, const UINT8 *rows)
{
    UINT32 line_off = vs.line_offset;

    for (UINT32 gy = 0; gy < vs.vbe.yres; gy++) {
        if (rows && !(rows[gy >> 3] & (1u << (gy & 7)))) continue;   /* §vbe-dirty */
        UINT8 *src = vs.memory + vs.vbe.virtual_start + gy * line_off;
        UINT32 *row = dst->pixels + gy * dst->stride;
        for (UINT32 gx = 0; gx < vs.vbe.xres; gx++) {
            UINT32 off = gx * 3;
            UINT32 b = src[off];
            UINT32 g = src[off + 1];
            UINT32 r = src[off + 2];
            row[gx] = (r << 16) | (g << 8) | b;
        }
    }
}

/* ================================================================== */
/* Render 32bpp (fastest path — near direct copy)                      */
/* ================================================================== */

static void render_vbe_32bpp(surface_t *dst, const UINT8 *rows)
{
    UINT32 line_off = vs.line_offset;

    for (UINT32 gy = 0; gy < vs.vbe.yres; gy++) {
        if (rows && !(rows[gy >> 3] & (1u << (gy & 7)))) continue;   /* §vbe-dirty */
        UINT32 *src = (UINT32 *)(vs.memory + vs.vbe.virtual_start + gy * line_off);
        UINT32 *row = dst->pixels + gy * dst->stride;
        for (UINT32 gx = 0; gx < vs.vbe.xres; gx++) {
            /* Guest format: 0x00RRGGBB (메모리 B·G·R·X — VBE 모드 정보 red_pos 16 · blue_pos 0, 24 bpp 경로와 같음) = surface 그대로.
             * ★예전엔 0x00BBGGRR 로 읽어 빨강·파랑이 뒤바뀌었다 (12-03 X1: XP 블리스 하늘이 주황) */
            row[gx] = src[gx] & 0x00FFFFFFu;
        }
    }
}

/* ================================================================== */
/* Main VBE render dispatch                                            */
/* ================================================================== */

/* ★§vbe-dirty (12-10 · 대조 벤치 H1) — 정지 화면에서도 매 프레임 1024×768×32 (3 MB) 를 통째로 다시 그리던 것을 «바뀐 줄만».
 *   측정: XP HV 7-Zip — 그 렌더가 공유 L3 를 다퉈 게스트 IPC 0.92 (초당 한 번만 그리면 0.95 · QEMU 0.93–0.95).
 *   바뀐 곳 = KVM 더티 로그가 본 LFB 페이지 (kvm_backend_vram_dirty).  그 밖의 길로 VRAM · 화면 뜻이 바뀌었을 수 있으면 (g_vram_ugen —
 *   VGA/DISPI 포트 · 장치 MMIO 쓰기 · 엔진 전환 · 슬롯 바뀜 · 스냅샷) 통째로.  HV 엔진에서만 (JIT 의 쓰기는 로그에 없다).
 *   게시는 버퍼를 돌려 쓰므로 (swap) 버퍼마다 «아직 못 받은 줄» 을 따로 쌓는다.  아무 줄도 안 바뀌면 dirty 를 안 찍는다 → 게시도 없다.
 *   VBE_DIRTY=0 = 예전 (늘 통째) · VBE_DIRTY_CHECK=1 = 안 그린 줄이 VRAM 과 다른지 센다 (진단). */
#define VD_MAXY   4096u
#define VD_SLOTS  4u
typedef struct { const UINT32 *pix; UINT8 pend[VD_MAXY / 8]; BOOLEAN valid; } vd_slot_t;
static vd_slot_t g_vd[VD_SLOTS];
static UINT32 g_vd_rr;
static struct { UINT64 ugen; UINT32 xres, yres, bpp, line, start, stride; const UINT8 *mem; } g_vd_last;
static UINT64 g_vd_full, g_vd_part, g_vd_none, g_vd_rows;
extern BOOLEAN kvm_backend_vram_dirty(const UINT8 *base, UINT64 len, UINT8 *bits);
extern void    kvm_backend_vram_log(BOOLEAN on);
/* §vbe-dirty 적응 — 화면 대부분이 매 프레임 바뀌면 (게임 · 동영상) 로그의 쓰기 폴트가 «바뀐 줄만» 의 이득보다 크다.
 *   잰 값 (12-10 · Ryzen 2200G = PML 없음): XP 640×480 창 Quake 2 소프트 — 보이는 페이지 59 % 가 매 프레임 바뀜 → 46.2 fps (로그 없음 47.5).
 *   그래서 보이는 페이지의 VBE_DIRTY_PCT (기본 25) % 넘게 바뀐 프레임이 3 번 잇달면 로그를 끄고 통째로 그린다.  끈 뒤 2 초 (120 프레임) 에
 *   다시 켜 보고, 또 바쁘면 쉬는 길이를 두 배로 (최대 32 초).  조용해지면 다시 2 초부터. */
static UINT32 g_vd_hot, g_vd_off_left, g_vd_back = 120, g_vd_offs;
static int vd_knob(const char *n) { const char *e = getenv(n); return e ? atoi(e) : -1; }
static UINT8 g_vd_pg[(64u << 20) / 4096u / 8u];
/* 이번 프레임에 그릴 줄 (rows) 을 정한다.  반환 FALSE = 통째로.  *none = 그릴 줄이 없다. */
static BOOLEAN vd_plan(surface_t *dst, UINT8 *rows, BOOLEAN *none)
{
    static int on = -2;
    if (on == -2) { on = vd_knob("VBE_DIRTY"); if (on < 0) on = 1; }
    *none = FALSE;
    vd_slot_t *sl = NULL;
    for (UINT32 i = 0; i < VD_SLOTS; i++) if (g_vd[i].pix == dst->pixels) { sl = &g_vd[i]; break; }
    if (!sl) { sl = &g_vd[g_vd_rr++ % VD_SLOTS]; sl->pix = dst->pixels; sl->valid = FALSE; }
    const UINT32 yres = vs.vbe.yres, line = vs.line_offset;
    const UINT64 ug = g_vram_ugen;
    const BOOLEAN same = on == 1 && vcpu_cpu() == VCPU_CPU_HV_ONLY && !vga_card_is_vmsvga()
        && yres <= VD_MAXY && line
        && g_vd_last.ugen == ug && g_vd_last.xres == vs.vbe.xres && g_vd_last.yres == yres && g_vd_last.bpp == vs.vbe.bpp
        && g_vd_last.line == line && g_vd_last.start == vs.vbe.virtual_start && g_vd_last.stride == dst->stride && g_vd_last.mem == vs.memory;
    const UINT64 lo = vs.vbe.virtual_start, hi = lo + (UINT64)yres * line;
    BOOLEAN known = FALSE;
    if (on == 1 && g_vd_off_left) {                            /* 적응 — 로그를 쉬는 중 */
        if (--g_vd_off_left == 0) kvm_backend_vram_log(TRUE);
    } else if (on == 1 && line && vs.memsize && hi <= vs.memsize && vs.memsize <= (64u << 20)) {
        memset(g_vd_pg, 0, (vs.memsize / 4096u + 7u) / 8u);
        known = kvm_backend_vram_dirty(vs.memory, vs.memsize, g_vd_pg);   /* 늘 거둔다 — 통째로 그린 프레임 뒤에도 로그가 새로 시작한다 */
    }
    g_vd_last.ugen = ug; g_vd_last.xres = vs.vbe.xres; g_vd_last.yres = yres; g_vd_last.bpp = vs.vbe.bpp;
    g_vd_last.line = line; g_vd_last.start = vs.vbe.virtual_start; g_vd_last.stride = dst->stride; g_vd_last.mem = vs.memory;
    if (!same || !known) {                                     /* 통째로 — 다른 버퍼는 뭐가 밀렸는지 모른다 */
        for (UINT32 i = 0; i < VD_SLOTS; i++) g_vd[i].valid = FALSE;
        sl->valid = TRUE; memset(sl->pend, 0, sizeof sl->pend);
        return FALSE;
    }
    UINT8 now[VD_MAXY / 8];
    memset(now, 0, sizeof now);
    UINT64 nhot = 0;
    for (UINT64 k = lo / 4096u; k <= (hi - 1) / 4096u; k++) {
        if (!(g_vd_pg[k >> 3] & (1u << (k & 7)))) continue;
        nhot++;
        UINT64 a = k * 4096u, b = a + 4096u;
        UINT64 y0 = a > lo ? (a - lo) / line : 0, y1 = (b - lo + line - 1) / line;
        if (y1 > yres) y1 = yres;
        for (UINT64 y = y0; y < y1; y++) now[y >> 3] |= (UINT8)(1u << (y & 7));
    }
    {   static int pct = -2; if (pct == -2) { pct = vd_knob("VBE_DIRTY_PCT"); if (pct < 0) pct = 25; }
        const UINT64 vis = (hi - 1) / 4096u - lo / 4096u + 1;
        static int burst = -2; if (burst == -2) { burst = vd_knob("VBE_DIRTY_BURST"); if (burst < 0) burst = 30; }
        if (pct > 0 && nhot * 100u > vis * (UINT64)pct) {
            /* §vd-burst (12-11) — 바쁜 프레임 «하나» 에 곧바로 로그를 쉰다.  창 열기·닫기는 바쁜 프레임이 1–2 개씩 몰려 오는
             *   덩어리라 «3 번 잇달아» 로는 안 걸렸고, 그 덩어리의 쓰기 폴트가 XP cmd 창 한 번에 ~2 000 (≈ 4.7 ms · QEMU 대비 차의 대부분).
             *   덩어리 = VBE_DIRTY_BURST (기본 30 = 0.5 s) 동안 통째로 그리기.  쉬고 와서도 또 바쁘면 (잇단 3 번째) 예전의 긴 쉼 (두 배씩). */
            kvm_backend_vram_log(FALSE);
            g_vd_offs++;
            if (++g_vd_hot >= 3 || burst == 0) {               /* 늘 바쁜 화면 (게임 · 동영상) — 길게 쉰다 */
                g_vd_off_left = g_vd_back;
                if (g_vd_back < 1920) g_vd_back *= 2;
                g_vd_hot = 0;
            } else {
                g_vd_off_left = (UINT32)burst;                 /* 덩어리 — 짧게 */
            }
        } else { g_vd_hot = 0; g_vd_back = 120; }
    }
    for (UINT32 i = 0; i < VD_SLOTS; i++)
        if (&g_vd[i] != sl) for (UINT32 j = 0; j < VD_MAXY / 8; j++) g_vd[i].pend[j] |= now[j];
    if (!sl->valid) {                                          /* 이 버퍼는 언제 그려졌는지 모른다 — 통째로 */
        sl->valid = TRUE; memset(sl->pend, 0, sizeof sl->pend);
        return FALSE;
    }
    BOOLEAN anyr = FALSE;
    for (UINT32 j = 0; j < (yres + 7) / 8; j++) { rows[j] = now[j] | sl->pend[j]; if (rows[j]) anyr = TRUE; }
    memset(sl->pend, 0, sizeof sl->pend);
    *none = !anyr;
    return TRUE;
}
void vga_render_vbe(surface_t *dst)
{
    /* 진단 노브 (12-10 · 대조 벤치 H1): `VBE_RENDER_DIV=N` — N 프레임에 한 번만 그린다 (정지 화면에서 렌더가 공유 L3 를
     *   다투는지 가르기).  제품 경로 아님. */
    static int div_ = -1, cnt_;
    if (div_ < 0) { const char *e = getenv("VBE_RENDER_DIV"); div_ = e ? atoi(e) : 0; }
    if (div_ > 1 && (++cnt_ % div_)) return;
    if (!dst || !dst->pixels) return;
    if (!vs.memory || !vs.vbe.enabled) return;
    if (vs.vbe.xres == 0 || vs.vbe.yres == 0) return;
    if (vs.vbe.xres > dst->w || vs.vbe.yres > dst->h) return;  /* 수용 불가 */

    surface_set_used(dst, vs.vbe.xres, vs.vbe.yres);

    UINT8 rowbuf[VD_MAXY / 8];
    BOOLEAN none = FALSE;
    const UINT8 *rows = vd_plan(dst, rowbuf, &none) ? rowbuf : NULL;
    UINT32 ry0 = 0, ry1 = vs.vbe.yres;
    if (rows && !none) {
        ry0 = vs.vbe.yres; ry1 = 0;
        for (UINT32 y = 0; y < vs.vbe.yres; y++) if (rows[y >> 3] & (1u << (y & 7))) { if (y < ry0) ry0 = y; ry1 = y + 1; g_vd_rows++; }
    }
    if (rows && none) ry0 = ry1 = 0;
    if (!rows) g_vd_full++; else if (none) g_vd_none++; else g_vd_part++;
    {   UINT64 t = g_vd_full + g_vd_part + g_vd_none;
        if (t >= 600) {
            serial_printf("[vbe-dirty] 프레임 통째 %lu · 일부 %lu (줄 %lu) · 없음 %lu · 로그 쉼 %u 번\n", g_vd_full, g_vd_part, g_vd_rows, g_vd_none, g_vd_offs);
            g_vd_offs = 0;
            g_vd_full = g_vd_part = g_vd_none = g_vd_rows = 0; } }
    if (rows && none && vd_knob("VBE_DIRTY_CHECK") != 1) return;   /* 진단 판은 «없음» 도 아래에서 대조한다 */
    switch (vs.vbe.bpp) {
    case 8:  render_vbe_8bpp(dst, rows);  break;
    case 15: render_vbe_15bpp(dst, rows); break;
    case 16: render_vbe_16bpp(dst, rows); break;
    case 24: render_vbe_24bpp(dst, rows); break;
    case 32: render_vbe_32bpp(dst, rows); break;
    default: return;
    }
    {   static int chk = -2;
        if (chk == -2) chk = vd_knob("VBE_DIRTY_CHECK");
        if (chk == 1 && rows && vs.vbe.bpp == 32) {            /* 진단 — 안 그린 줄이 VRAM 과 다른가 */
            /* 게스트는 다른 코어에서 계속 쓴다 — 거둔 «뒤» 의 쓰기는 다음 프레임 로그에 든다.  그래서 «지난 프레임에 달랐던 줄이 이번에도
             *   안 그려졌고 여전히 다르다» 만 누락으로 센다 (같은 버퍼일 때). */
            static UINT8 sus[VD_MAXY / 8]; static const UINT32 *sus_pix; static UINT64 bad;
            UINT32 nb = 0, nsus = 0;
            for (UINT32 gy = 0; gy < vs.vbe.yres; gy++) {
                const UINT32 *src = (const UINT32 *)(vs.memory + vs.vbe.virtual_start + gy * vs.line_offset);
                const UINT32 *row = dst->pixels + gy * dst->stride;
                const BOOLEAN drawn = (rows[gy >> 3] >> (gy & 7)) & 1u;
                BOOLEAN diff = FALSE;
                if (!drawn) for (UINT32 gx = 0; gx < vs.vbe.xres; gx++) if (row[gx] != (src[gx] & 0x00FFFFFFu)) { diff = TRUE; break; }
                if (diff && sus_pix == dst->pixels && ((sus[gy >> 3] >> (gy & 7)) & 1u)) nb++;
                if (diff) { sus[gy >> 3] |= (UINT8)(1u << (gy & 7)); nsus++; } else sus[gy >> 3] &= (UINT8)~(1u << (gy & 7));
            }
            sus_pix = dst->pixels;
            if (nb) { bad += nb; serial_printf("[vbe-dirty] ★누락 — 두 프레임 내리 안 그렸는데 VRAM 과 다른 줄 %u (누적 %lu) · 그린 줄 %u–%u\n", nb, bad, ry0, ry1); }
        } }

#if VGA_CARD_IDX == 0
    if (vga_card_is_vmsvga()) vmsvga_draw_cursor(dst);   /* §x3 — the SVGA hardware cursor over the frame */
#endif
    if (rows) { if (ry1 > ry0) surface_dirty_mark(dst, ry0, ry1 - ry0); }
    else surface_dirty_mark(dst, 0, vs.vbe.yres);
}

/* ================================================================== */
/* S3 ViRGE/DX enhanced (SVGA) render — increment 1: 8bpp packed        */
/* ================================================================== */

/* Decode the S3 enhanced display mode from the extended CRTC file
 * (vs.s3.crtc[]) + standard CRTC.  Returns TRUE + fills *out for a packed
 * 8/15/16bpp enhanced mode; FALSE for VGA/text, streams mode, or 24/32bpp
 * (not yet implemented).  Mirrors 86Box vid_s3_virge.c recalctimings
 * VGA-mode branch: enhanced highres = GR05[6] (256-colour shift) & CR3A[4],
 * bpp from CR67[7:4], stride = (CR13 | CR51[5:4]<<4) * 8. */
/* rep: streams primary PSFC = 001 — each source pixel and line shown twice
 * (MM8180[30:28], DB019-B 14472, §10.2.1 4031-4036; the window size MM81F4 is
 * the DISPLAYED size, 15151-15158). */
/* yrep / xsh: §s3-lowres (below) — scanlines per memory row (CR09) and the
 * output-dots-per-pixel shift of a low-resolution mode.  xres is the OUTPUT
 * width; a flat fetch reads pixel gx >> xsh of row gy / yrep. */
typedef struct { UINT32 xres, yres, stride, start, bpp, rep, yrep, xsh; } s3_mode_t;

/* §s3-lowres — a low-resolution mode: the raster repeats each memory row (CR09
 * max scan line, and bit 7 double scan) and each pixel spans two dots.
 *
 * Pandemonium's DirectDraw 320x240 «Thousands» (11-01).  Trio64 (enhanced
 * mode): CR01=4f · CR67=50 (16 bpp, two VCLKs a pixel → 320) · CR09=41 (two
 * scanlines a row) · CR12=df (480 lines) · CR13=a0.  ViRGE (streams mode):
 * CR67=3c · primary window 320 wide, 480 high · stride 640 · the same CR09=41.
 * Both decodes ignored CR09 and drew 480 distinct rows — the 240-row picture
 * and, below it, whatever followed it in VRAM (the back buffer: two copies
 * stacked) — and 320 dots across, a 320x480 strip on the glass.  86Box keeps
 * hdisp=320 and lets svga_poll repeat the rows (rowcount = CR09 & 0x1f, in
 * streams mode too: s3_virge_recalctimings only clamps dispend to pri_h),
 * so the raster is 320 pixels over the whole line, 240 rows each scanned
 * twice.  The row repeat is the one every other renderer uses
 * (vga_y_scanrepeat); the width rule is the Cirrus one (vga_cirrus_geometry
 * `hires`: a raster at least ~as tall as it is wide is low-res and its pixels
 * are drawn two dots wide — §lowres-source-width, Bochs' «double-scan and
 * taller than wide»).  `field_h` is the height before any interlace doubling,
 * where that rule is evaluated. */
static void s3_lowres(s3_mode_t *out, UINT32 field_h)
{
    out->yrep = (((UINT32)vs.CRTC.reg[0x09] & 0x1Fu) + 1u)
              * ((vs.CRTC.reg[0x09] & 0x80) ? 2u : 1u);
    if (field_h * 9u / 10u >= out->xres) {
        out->xres <<= 1;
        out->xsh = 1;
    }
}

static BOOLEAN s3_decode_mode(s3_mode_t *out)
{
    if (!vs.s3.active) return FALSE;

    UINT8 cr67 = vs.s3.crtc[0x67];
    out->rep = 0;
    out->yrep = 1;
    out->xsh  = 0;
    if (s3_streams_mode()) {
        /* Streams/overlay mode (CR67[3:2]=11) — MCIAVI enables it for HW video.
         * The PRIMARY scan-out now comes from the streams registers, not the
         * CRTC start/CR13 (86Box recalctimings streams branch: base =
         * pri_fb0/1, w = pri_w+1, h = pri_h, stride = pri_stride, bpp from
         * pri_ctrl[26:24]).  Rendering the primary here keeps the desktop
         * correct instead of falling through to the standard-VGA renderer,
         * which decoded the 8bpp enhanced framebuffer as Mode 13h and produced
         * the whole-screen distortion.  The SECONDARY video overlay (colour-
         * keyed composite) is not done yet — the video region shows the primary
         * framebuffer content, not the movie.  Degenerate/unprogrammed streams
         * geometry falls back to reject (bounded, VGA fallback) rather than
         * scanning garbage. */
        UINT32 sbpp;
        switch ((vs.s3.str_pri_ctrl >> 24) & 0x7) {
            case 3:  sbpp = 15; break;   /* KRGB-16 1.5.5.5 */
            case 5:  sbpp = 16; break;   /* RGB-16 5.6.5    */
            case 6:  sbpp = 24; break;
            case 7:  sbpp = 32; break;
            default: sbpp = 8;  break;   /* 0 = RGB-8 CLUT  */
        }
        /* ★24/32bpp used to be rejected here as "not yet implemented".  That is
         * the path the OEM s3virge.drv takes for 16.7M colour, so the rejection
         * dropped the mode out of the enhanced scan-out entirely and the legacy
         * indexed renderer painted the framebuffer as 8bpp — a correctly laid
         * out desktop made of noise.
         *
         * MEASURED 2026-08-02, Win3.1-KR + s3virge.drv at 640x480 16.7M
         * (`[geom] C S3` at the console `shot`):
         *     CR3A=15  CR67=dc  ->  reject
         * `0xdc & 0x0c == 0x0c` is STREAMS mode, so the decode never reached the
         * CR67 upper-nibble arm below — it died on this line.  Both VBIOSes
         * showed it, which is what said "device, not firmware".
         *
         * Nothing else is needed to serve them: the render switch below already
         * has 15/16/24/32 arms, and the streams branch hands it the geometry
         * from the streams registers the same way it does for 8/15/16. */
        UINT32 sw     = (UINT32)vs.s3.str_pri_w + 1;
        UINT32 sh     = (UINT32)vs.s3.str_pri_h;
        UINT32 sstr   = vs.s3.str_pri_stride;
        UINT32 sbase  = (vs.s3.str_buffer_ctrl & 1) ? vs.s3.str_pri_fb1
                                                    : vs.s3.str_pri_fb0;
        if (sw <= 1 || sh == 0 || sstr == 0) return FALSE;   /* unprogrammed */
        out->bpp    = sbpp;
        out->xres   = sw;
        out->yres   = sh;
        out->stride = sstr;
        out->start  = sbase;
        /* 010 (interpolation) has no formula in the book — shown unscaled */
        out->rep    = (((vs.s3.str_pri_ctrl >> 28) & 7u) == 1u) ? 1u : 0u;
        if (!out->rep) s3_lowres(out, sh);   /* §s3-lowres — PSFC 001 already doubles */
        return TRUE;
    }
    /* Enhanced packed mode marker = CR3A[4] (enhanced-mode enable) + graphics
     * alpha (not text).  NOT GR05[6]: the VBIOS sets the 256-colour shift bit
     * for some resolutions (640x480) but not others (800x600), so keying on it
     * mis-rejects the latter — CR3A[4] is set for every enhanced mode. */
    if (!(vs.s3.crtc[0x3a] & 0x10))          return FALSE;   /* not enhanced */
    /* §virge-enh8-pair — the ViRGE ALSO requires GR05 bit 6
     * (`(gdcreg[5] & 0x40) && (crtc[0x3a] & 0x10)`, vid_s3_virge.c:917); the
     * Trio64's gate has no GR05 term (vid_s3.c:3773).  The comment above used
     * to say keying on it mis-rejects 800x600 because our VBIOS leaves the bit
     * clear there — true, and that is exactly what the CR3A write-side force in
     * vga_regs.c §virge-enh8-pair supplies.  The two halves go in together. */
    if (!vga_s3_is_trio64() && !(vs.graphics_ctrl.shift_reg & 0x02))
        return FALSE;
    if (!vs.graphics_ctrl.graphics_alpha)    return FALSE;   /* text mode */

    UINT32 bpp;
    switch (cr67 >> 4) {
        case 2: case 3: bpp = 15; break;
        case 4: case 5: bpp = 16; break;
        case 7:         bpp = 24; break;
        case 13:        bpp = 32; break;
        default:        bpp = 8;  break;
    }
    /* ★24bpp IS reached on this card — the rejection that stood here was based
     * on too narrow a measurement.  It read: "the OEM S3 driver's 16.7M modes
     * program CR67=0xD0 — bpp 32 — so nothing reaches 24bpp".  True of the
     * s3vsnd family; FALSE of **s3virge.drv**, which this ViRGE master ships and
     * whose 16.7M is `color-format=24` in SYSTEM.INI [DISPLAY].
     *
     * MEASURED 2026-08-02 at 640x480 16.7M: the Windows desktop laid out
     * correctly (window frames, IME bar in the right places) and every pixel was
     * noise with the bottom quarter black — the signature of a mode that fell
     * out of the enhanced path and got scanned as something else.  Both VBIOSes
     * showed it, which is what said "device, not firmware".
     *
     * 86Box maps the same nibble the same way (vid_s3.c case 0x67: 3->15,
     * 5->16, 7->24, 13->32) and has svga_render_24bpp_highres for it. */

    UINT32 rowoffset = (UINT32)vs.CRTC.reg[0x13] |
                       (((UINT32)vs.s3.crtc[0x51] & 0x30) << 4);

    /* ★NO STRIDE-vs-CHARACTER-COUNT TEST HERE.  One used to stand on this line:
     *
     *     if (bpp == 8 && rowoffset < (UINT32)vs.CRTC.reg[0x01] + 1) return FALSE;
     *
     * meant to tell a real enhanced mode from a pixel-doubled Mode 13h that had
     * inherited CR3A[4] from a previous enhanced mode, and its comment claimed
     * it "matches 86Box using dots_per_clock".  It does not: the oracle's gate
     * for this card is two bits and nothing else —
     *
     *     svga->lowres = !((gdcreg[5] & 0x40) && (crtc[0x3a] & 0x10));
     *     if ((gdcreg[5] & 0x40) && (crtc[0x3a] & 0x10))
     *         switch (svga->bpp) { case 8: render = svga_render_8bpp_highres; ...
     *                                        (vid_s3_virge.c, VGA-mode branch)
     *
     * — no comparison against CR01 anywhere in the file.  The test was ours.
     *
     * MEASURED 2026-08-02, Win3.1-KR + s3virge.drv, Koumei opening video: when
     * the player leaves streams mode it clears CR67 to 0x00 and leaves CR13 at
     * 0x50 (the value it used during playback; 0x80 before it).  So rowoffset =
     * 80 against CR01+1 = 128, the test fired, the enhanced decode returned
     * FALSE, and the frame fell to the legacy indexed renderer, which walked the
     * 1024-byte-per-row desktop at line_offset 160 — the whole screen smeared
     * into horizontal noise.  The four-snapshot capture (Preplay / Start / End /
     * Return) puts the register change and the reject in the same step.
     *
     * ★What the test was PAPERING OVER stays open: if a standard mode set can
     * leave CR3A[4] set, that is our VBIOS failing to clear it, and the place to
     * fix it is the VBIOS — not a heuristic in the renderer that guesses which
     * mode the guest meant.  A guess that disagrees with the oracle turns one
     * firmware gap into a rendering divergence on every mode whose stride
     * happens to be narrow. */

    out->bpp    = bpp;
    /* Width = character clocks x dots per clock, with the S3 extension bit.
     *   - dots: SR01[3] set = 16 pixels per clock (86Box vid_svga.c
     *     recalctimings `hdisp *= (seqregs[1] & 8) ? 16 : 8`).
     *   - CR5D[1]: horizontal-display-end bit 8 (86Box `hdisp |= 0x100 *
     *     dots_per_clock`).  Hi-colour wide modes NEED it: 1280x1024x16
     *     fetches 2560 bytes/row = 320 characters, which does not fit the
     *     8-bit CR01 — the VBIOS programs CR01=0x3F + CR5D[1].  Without it
     *     the decode collapsed to a left strip. */
    UINT32 dots  = (vs.sequencer.reg1 & 0x08) ? 16u : 8u;
    UINT32 chars = (UINT32)vs.CRTC.reg[0x01] + 1;
    if (vs.s3.crtc[0x5d] & 0x02) chars += 0x100;
    out->xres   = chars * dots;
    /* 15/16bpp: two bytes per pixel through the same byte-counting CRTC —
     * 86Box halves hdisp for every ViRGE below GX2 (recalctimings
     * `svga->hdisp >>= 1` under case 15/16), so the DX shows half the
     * character-clock width in pixels. */
    if (bpp == 15 || bpp == 16) out->xres >>= 1;
    /* Height, with the S3 extension bit CR5E[1] = vertical-display-end
     * bit 10 (86Box `dispend |= 0x400`) — 1200-line modes overflow the
     * standard 10-bit field. */
    out->yres   = (UINT32)vs.vertical_display_end + 1;
    if (vs.s3.crtc[0x5e] & 0x02)
        out->yres = ((UINT32)vs.vertical_display_end | 0x400) + 1;
    /* Interlaced modes: the CRTC is programmed with FIELD timings — half the
     * frame — and the two fields weave over one linear framebuffer (86Box
     * svga_poll steps displine and memaddr by two rows when interlaced).  The
     * S3 VBIOS/driver runs 1280x1024 this way; without the doubling only the
     * top half of the desktop was scanned out.
     *
     * §one reader (vga_regs.c vga_interlace) for WHICH bit says so — this used
     * to test CR42[5] inline, and the same rule spelled out inline in three
     * places is how the legacy planar path ended up with no copy of it at all
     * and clipped Win3.1's 1280x1024x16 desktop in half.  The doubling itself
     * stays here because this function builds its height from the raw display
     * end, not from vga_vdisplay_end(). */
    s3_lowres(out, out->yres);           /* §s3-lowres — field height, before interlace */
    if (vga_interlace()) out->yres <<= 1;
    out->stride = rowoffset * 8;
    /* Display start = CR0C/0D | ma_ext<<16, in dwords (86Box memaddr_latch:
     * `((crtc[0xc] << 8) | crtc[0xd]) ... |= ma_ext << 16`, scanned out as
     * `<< 2`).  ma_ext (CR69/CR31/CR51 latch, vga_state.h) is what lets a
     * start reach past 64K dwords = 256KB — every 800x600+ VESA page flip
     * lands there, and dropping it wrapped the screen with a per-flip drift
     * (Duke3D). */
    out->start  = ((((UINT32)vs.CRTC.reg[0x0c] << 8) |
                     (UINT32)vs.CRTC.reg[0x0d]) |
                    ((UINT32)vs.s3.ma_ext << 16)) * 4;
    return TRUE;
}

/*
 * S3 hardware cursor overlay (86Box s3_virge_hwcursor_draw).  CR55[4]
 * selects the X11 truth table (DB019-B 7308-7312) over the Windows one.
 *
 * The bitmap is 64x64 with two interleaved 1bpp planes, 16 bytes per row:
 * plane A (AND) clear means "draw", and then plane B (XOR) picks foreground
 * vs background; plane A set with plane B set inverts the destination, which
 * is how the I-beam and cross cursors stay visible over any background.
 * hwc_addr already includes the yoff*16 row skip, and the first hwc_xoff
 * columns are skipped so a cursor hotspot can sit left of its origin.
 */

/* 5:5:5 / 5:6:5 → RGB888, the same zero-filling (<<3 / <<2) expansion as the
 * VBE hi-colour paths above so an identical guest pixel value renders the
 * same through every scan-out.
 *
 * ★DO NOT "FIX" THIS TOWARD THE ORACLE.  86Box scales to full range instead
 * (video.c calc_15to32/calc_16to32: `(v/31.0)*255.0`), so every hi-colour
 * pixel differs from ours by a step or two and five rows of vgamset-virge
 * diverge on the screen CRC.  The vendor settles it against 86Box: the S3
 * ViRGE databook (DB019-B, 1996-08) §10.2.1, on the streams processor's
 * conversion of the primary stream to RGB-24 —
 *
 *     "Each color byte is padded as required with low order zeros."
 *
 * — with RGB-16 (5.6.5) listed as a primary-stream input format in §10.1.1.
 * So RGB565 white really is (248,252,248) on real silicon, not (255,255,255),
 * and matching the oracle here would make US wrong.  Filed as an upstream
 * defect: docs/oracle/UPSTREAM-DEFECTS.md §1.10.
 *
 * Note this is NOT the same mechanism as vga_dac8() (vga_state.h), which
 * deliberately copies 86Box's 6-bit DAC curve: that one is an ANALOGUE DAC
 * where no integer formula is the hardware answer, this one is a digital pad
 * the databook specifies. */
static inline UINT32 expand_555(UINT32 v)
{
    return ((((v >> 10) & 0x1F) << 3) << 16)
         | ((((v >>  5) & 0x1F) << 3) <<  8)
         |  (( v        & 0x1F) << 3);
}

static inline UINT32 expand_565(UINT32 v)
{
    return ((((v >> 11) & 0x1F) << 3) << 16)
         | ((((v >>  5) & 0x3F) << 2) <<  8)
         |  (( v        & 0x1F) << 3);
}

/* §hicolor-lut — expand_555 / expand_565 as two byte tables each.  Every output
 * bit of either expansion is a plain copy of one input bit (shifts and masks, no
 * replication), so the result is the OR of what the low byte contributes and
 * what the high byte contributes: px = T[0][lo] | T[1][hi].  Two loads and an OR
 * instead of three shift/mask/merge chains a pixel (measured: 16 bpp 1024x768
 * Win95 Trio64, 95 % of the render worker was expand_565 + its loop).
 * T[0..1] = 5:5:5, T[2..3] = 5:6:5; built once, before any thread renders. */
static UINT32 g_hc_lut[4][256];
__attribute__((constructor)) static void hc_lut_init(void)
{
    for (UINT32 b = 0; b < 256u; b++) {
        g_hc_lut[0][b] = expand_555(b);       g_hc_lut[1][b] = expand_555(b << 8);
        g_hc_lut[2][b] = expand_565(b);       g_hc_lut[3][b] = expand_565(b << 8);
    }
}

/* §flat-fast — one row of a flat (packed, one run per row) mode to 0x00RRGGBB.
 *
 * The fetch is `src[(base + i) & mask]` per BYTE — the scan-out counter wraps at
 * the display mask, so it must be.  But a row wraps only when it straddles the
 * mask's end, which an ordinary mode never does; then the row is one plain run
 * and the conversion can read it through a pointer, word at a time, with no
 * per-byte masking (and the compiler can vectorise it).  flat_row() is that
 * conversion written once; flat_line() calls it with the run (base 0, no mask —
 * constants the inliner folds) when the row does not wrap, and with the masked
 * fetch when it does.  Same bytes, same order, same arithmetic either way.
 *
 *   fmt 8  : pal[b]               (§pal256 — the caller picks the table)
 *   fmt 15 : 5:5:5, or pal[b0] when mix and bit 15 (Cirrus HDR[4] 32K mix)
 *   fmt 16 : 5:6:5 · fmt 24 : B,G,R · fmt 32 : B,G,R,X
 *   sh     : source pixel = gx >> sh (low-res dot doubling, streams repeat) */
static inline __attribute__((always_inline))
void flat_row(UINT32 *row, UINT32 w, UINT32 fmt, UINT32 sh, const UINT8 *src,
              UINT32 base, UINT32 mask, const UINT32 *pal, UINT32 mix)
{
#define FB(i) src[(base + (UINT32)(i)) & mask]
    switch (fmt) {
    case 8:
        for (UINT32 gx = 0; gx < w; gx++) row[gx] = pal[FB(gx >> sh)];
        break;
    case 15: {
        const UINT32 *lo = g_hc_lut[0], *hi = g_hc_lut[1];   /* §hicolor-lut (bit 15 is in no field) */
        for (UINT32 gx = 0; gx < w; gx++) {
            UINT32 o = (gx >> sh) * 2u, b0 = FB(o), b1 = FB(o + 1u);
            row[gx] = (mix && (b1 & 0x80u)) ? pal[b0] : (lo[b0] | hi[b1]);
        }
        break;
    }
    case 16: {
        const UINT32 *lo = g_hc_lut[2], *hi = g_hc_lut[3];   /* §hicolor-lut */
        for (UINT32 gx = 0; gx < w; gx++) {
            UINT32 o = (gx >> sh) * 2u;
            row[gx] = lo[FB(o)] | hi[FB(o + 1u)];
        }
        break;
    }
    case 24:
        for (UINT32 gx = 0; gx < w; gx++) {
            UINT32 o = (gx >> sh) * 3u;
            row[gx] = ((UINT32)FB(o + 2u) << 16) | ((UINT32)FB(o + 1u) << 8) | (UINT32)FB(o);
        }
        break;
    case 32:
        for (UINT32 gx = 0; gx < w; gx++) {
            UINT32 o = (gx >> sh) * 4u;
            row[gx] = ((UINT32)FB(o + 2u) << 16) | ((UINT32)FB(o + 1u) << 8) | (UINT32)FB(o);
        }
        break;
    default:
        break;
    }
#undef FB
}

/* §flat-vec — the non-wrapping, undoubled (sh == 0) direct-colour run read a
 * whole pixel at a time.  Little-endian, so a 16-bit load is b0 | b1 << 8 and a
 * 32-bit load's low 24 bits are B,G,R: the same value flat_row assembles byte by
 * byte, as shifts and masks on four pixels at once (no table, no byte merge).
 *
 * §nt-row — and the four are written with a NON-TEMPORAL store.  The surface is
 * read by the presenter on another core, so an ordinary store first has to take
 * each 64-byte line back into this core's cache (a read-for-ownership) — that,
 * not the conversion, was the cost (measured, Win95 Trio64 1024x768 8 bpp: 65 →
 * 34 us a render run with the store alone changed).  A streaming store skips the
 * ownership read; the sfence at the end orders the row before the run's
 * completion is published.  Needs a 16-byte aligned row and w % 4 == 0, else
 * returns 0 and the caller takes the ordinary path.  24 bpp gathers its four
 * pixels byte-wise (a 4-byte load would read past the run's last byte); 8 bpp
 * looks its four up in the palette.
 * Returns 0 for the formats it does not do. */
static int flat_run_vec(UINT32 *__restrict row, UINT32 w, UINT32 fmt, const UINT8 *__restrict p,
                        const UINT32 *pal, UINT32 mix)
{
    if (((uintptr_t)row & 15u) || (w & 3u)) return 0;
    __m128i *d = (__m128i *)row;
    const size_t n4 = w >> 2;
    switch (fmt) {
    case 8:
        for (size_t i = 0; i < n4; i++) {
            const UINT8 *q = p + i * 4u;
            _mm_stream_si128(d + i, _mm_set_epi32((int)pal[q[3]], (int)pal[q[2]], (int)pal[q[1]], (int)pal[q[0]]));
        }
        break;
    case 15: {
        if (mix) return 0;
        const __m128i z = _mm_setzero_si128(), mr = _mm_set1_epi32(0x7C00), mg = _mm_set1_epi32(0x03E0), mb = _mm_set1_epi32(0x001F);
        for (size_t i = 0; i < n4; i++) {
            __m128i x = _mm_unpacklo_epi16(_mm_loadl_epi64((const __m128i *)(p + i * 8u)), z);
            __m128i o = _mm_or_si128(_mm_or_si128(_mm_slli_epi32(_mm_and_si128(x, mr), 9),
                                                  _mm_slli_epi32(_mm_and_si128(x, mg), 6)),
                                     _mm_slli_epi32(_mm_and_si128(x, mb), 3));
            _mm_stream_si128(d + i, o);
        }
        break;
    }
    case 16: {
        const __m128i z = _mm_setzero_si128(), mr = _mm_set1_epi32(0xF800), mg = _mm_set1_epi32(0x07E0), mb = _mm_set1_epi32(0x001F);
        for (size_t i = 0; i < n4; i++) {
            __m128i x = _mm_unpacklo_epi16(_mm_loadl_epi64((const __m128i *)(p + i * 8u)), z);
            __m128i o = _mm_or_si128(_mm_or_si128(_mm_slli_epi32(_mm_and_si128(x, mr), 8),
                                                  _mm_slli_epi32(_mm_and_si128(x, mg), 5)),
                                     _mm_slli_epi32(_mm_and_si128(x, mb), 3));
            _mm_stream_si128(d + i, o);
        }
        break;
    }
    case 24:
        for (size_t i = 0; i < n4; i++) {
            const UINT8 *q = p + i * 12u;
            _mm_stream_si128(d + i, _mm_set_epi32((int)((UINT32)q[11] << 16 | (UINT32)q[10] << 8 | q[9]),
                                                  (int)((UINT32)q[8]  << 16 | (UINT32)q[7]  << 8 | q[6]),
                                                  (int)((UINT32)q[5]  << 16 | (UINT32)q[4]  << 8 | q[3]),
                                                  (int)((UINT32)q[2]  << 16 | (UINT32)q[1]  << 8 | q[0])));
        }
        break;
    case 32: {
        const __m128i m = _mm_set1_epi32(0x00FFFFFF);
        for (size_t i = 0; i < n4; i++)
            _mm_stream_si128(d + i, _mm_and_si128(_mm_loadu_si128((const __m128i *)(p + i * 16u)), m));
        break;
    }
    default:
        return 0;
    }
    _mm_sfence();
    return 1;
}

static void flat_line(UINT32 *row, UINT32 w, UINT32 fmt, UINT32 sh, const UINT8 *vram,
                      UINT32 sbase, UINT32 mask, const UINT32 *pal, UINT32 mix)
{
    if (!w) return;
    const UINT32 bpp_b = fmt == 32 ? 4u : fmt == 24 ? 3u : fmt == 8 ? 1u : 2u;
    const UINT32 bytes = ((w - 1u) >> sh) * bpp_b + bpp_b;   /* last byte read + 1 */
    const UINT32 o = sbase & mask;
    if (vs.memsize && mask <= vs.memsize - 1u && (UINT64)o + bytes <= (UINT64)mask + 1u) {
        const UINT8 *p = vram + o;
        if (sh == 0 && flat_run_vec(row, w, fmt, p, pal, mix)) goto done;
        switch (fmt) {      /* constant fmt / sh per call — let each loop specialise */
        case 8:
            if (sh == 0) flat_row(row, w, 8, 0, p, 0, ~0u, pal, 0);
            else         flat_row(row, w, 8, sh, p, 0, ~0u, pal, 0);
            break;
        case 15:
            if (sh == 0) flat_row(row, w, 15, 0, p, 0, ~0u, pal, mix);
            else         flat_row(row, w, 15, sh, p, 0, ~0u, pal, mix);
            break;
        case 16:
            if (sh == 0) flat_row(row, w, 16, 0, p, 0, ~0u, pal, 0);
            else         flat_row(row, w, 16, sh, p, 0, ~0u, pal, 0);
            break;
        case 24:
            if (sh == 0) flat_row(row, w, 24, 0, p, 0, ~0u, pal, 0);
            else         flat_row(row, w, 24, sh, p, 0, ~0u, pal, 0);
            break;
        case 32:
            if (sh == 0) flat_row(row, w, 32, 0, p, 0, ~0u, pal, 0);
            else         flat_row(row, w, 32, sh, p, 0, ~0u, pal, 0);
            break;
        default: break;
        }
    done:
        return;
    }
    flat_row(row, w, fmt, sh, vram, sbase, mask, pal, mix);
}

/* Trio64 CR45 b4 HWGC 1280: the pattern lives in «the last 512 bytes in each
 * 2-KByte line» (8 bpp) / «the last 256 bytes in each 1-KByte line» (4 bpp) of
 * the cursor start address (DB014-B 10307-10313; t64res hwc_1280) — pattern
 * byte k of the contiguous layout is fetched from there. */
static UINT8 hwc_byte(UINT32 a, UINT32 bpp)
{
    if (vs.s3.crtc[0x45] & 0x10) {     /* CR45 b4 HWGC 1280 — both S3 parts (DB014-B 10307-10313, DB019-B CR45) */
        UINT32 st = ((((UINT32)vs.s3.crtc[0x4c] << 8) | vs.s3.crtc[0x4d]) & 0x0FFFu) * 1024u;
        UINT32 k  = a - st;
        a = (bpp <= 4) ? st + (k / 256u) * 1024u + 768u  + (k % 256u)
                       : st + (k / 512u) * 2048u + 1536u + (k % 512u);
    }
    return vs.memory[a % vs.memsize];
}

static void s3_draw_hwcursor(surface_t *dst, UINT32 xres, UINT32 yres, UINT32 bpp)
{
    if (!vs.s3.active || !vs.s3.hwcl_ena || !vs.memory || !vs.memsize) return;

    /* Rows drawn = 64 - yoff (86Box vid_svga.c:1367,
     * `hwcursor_on = cur_ysize - yoff`).  yoff is the start row inside the
     * 64x64 pattern and is ALREADY folded into hwc_addr, so drawing a full
     * 64 rows regardless reads past the 1 KB bitmap into unrelated VRAM.
     * The Win3.1 driver parks yoff at 0x3F for many frames at a time — that
     * is its way of hiding the pointer (1 row left), and honouring the bound
     * is what makes it disappear instead of painting garbage. */
    UINT32 rows = (vs.s3.hwcl_yoff < 64) ? (64u - vs.s3.hwcl_yoff) : 0u;

    /* Cursor colours by scan-out depth (86Box s3_virge_hwcursor_draw): 8bpp
     * looks the low byte up through the palette; 15/16bpp take the low word
     * as a direct colour; 32bpp takes the register as a direct 24-bit colour.
     *
     * The 32bpp arm is NOT the 8bpp one.  Sending it through the palette makes
     * the pointer's white interior resolve to whatever index 0xFF happens to
     * hold — black, under Win3.1 — so the arrow came out a solid black blob
     * instead of white-filled with a black outline.
     *
     * ★24bpp SHARES THAT ARM, and the comment that used to stand here said it
     * did not matter because we refused 24bpp modes outright.  That premise was
     * removed the day the streams-path rejection came out (16.7M colour is the
     * OEM driver's `color-format=24`), and the case went live with no arm — so
     * 24bpp fell to `default` and took the 8bpp palette lookup, reproducing the
     * exact black-blob pointer the 32bpp note above describes.
     *
     * The oracle for THIS card is vid_s3_virge.c (s3_virge_hwcursor_draw), not
     * vid_s3.c — the two S3 families are two files and their renderer decisions
     * differ.  There: `case 24: case 32: fg = virge->hwc_fg_col; ...`, one arm
     * for both.
     *
     * ★WHY IT ONLY SHOWED WITH OUR VBIOS.  The bug is in this switch and is
     * firmware-independent, but the palette entry the wrong arm lands on is
     * not: index 0xFF is white after the real ROM's DAC init and black after
     * ours, so the same broken path draws a correct-looking pointer on one and
     * a black one on the other.  "Works with the real ROM" was the palette
     * masking the defect, not a VBIOS gap. */
    UINT32 fg, bg;
    switch (bpp) {
    case 24:
    case 32:
        fg = vs.s3.hwcl_fg_col & 0xFFFFFF;
        bg = vs.s3.hwcl_bg_col & 0xFFFFFF;
        break;
    case 15:
        fg = expand_555(vs.s3.hwcl_fg_col & 0xFFFF);
        bg = expand_555(vs.s3.hwcl_bg_col & 0xFFFF);
        break;
    case 16:
        fg = expand_565(vs.s3.hwcl_fg_col & 0xFFFF);
        bg = expand_565(vs.s3.hwcl_bg_col & 0xFFFF);
        break;
    default: {
        UINT8 fi = (UINT8)(vs.s3.hwcl_fg_col & 0xFF) & vs.pel.mask;
        UINT8 bi = (UINT8)(vs.s3.hwcl_bg_col & 0xFF) & vs.pel.mask;
        fg = ((UINT32)vga_dac8(vs.pel.data[fi].red)   << 16)
           | ((UINT32)vga_dac8(vs.pel.data[fi].green) <<  8)
           |  (UINT32)vga_dac8(vs.pel.data[fi].blue);
        bg = ((UINT32)vga_dac8(vs.pel.data[bi].red)   << 16)
           | ((UINT32)vga_dac8(vs.pel.data[bi].green) <<  8)
           |  (UINT32)vga_dac8(vs.pel.data[bi].blue);
        break;
    }
    }

    const BOOLEAN x11 = (vs.s3.crtc[0x55] & 0x10) != 0;
    for (UINT32 row = 0; row < rows; row++) {
        UINT32 sy = (UINT32)vs.s3.hwcl_y + row;
        if (sy >= yres) break;
        UINT32 *line = dst->pixels + (UINTN)sy * dst->stride;
        UINT32  base = vs.s3.hwcl_addr + row * 16;
        INT32   offset = (INT32)vs.s3.hwcl_x - (INT32)vs.s3.hwcl_xoff;

        for (UINT32 grp = 0; grp < 4; grp++) {
            UINT32 a = base + grp * 4;
            UINT16 d0 = (UINT16)(((UINT32)hwc_byte(a, bpp) << 8) | hwc_byte(a + 1, bpp));
            UINT16 d1 = (UINT16)(((UINT32)hwc_byte(a + 2, bpp) << 8) | hwc_byte(a + 3, bpp));
            for (int xx = 0; xx < 16; xx++) {
                if (offset >= (INT32)vs.s3.hwcl_x && offset < (INT32)xres) {
                    if (x11) {          /* CR55 b4: DB019-B 7308-7312 X11 column */
                        if (d0 & 0x8000) line[offset] = (d1 & 0x8000) ? fg : bg;
                    } else if (!(d0 & 0x8000)) {
                        line[offset] = (d1 & 0x8000) ? fg : bg;
                    } else if (d1 & 0x8000) {
                        line[offset] ^= 0xFFFFFF;
                    }
                }
                offset++;
                d0 = (UINT16)(d0 << 1);
                d1 = (UINT16)(d1 << 1);
            }
        }
    }
}

BOOLEAN vga_s3_svga_active(void)
{
    s3_mode_t m;
    return s3_decode_mode(&m);
}

/*
 * S3 ViRGE SECONDARY stream overlay — composite the video plane over the
 * already-rendered primary via colour-key (86Box s3_virge streams path).
 *
 * The video codec (MCIAVI/WinG) decodes each frame into the secondary buffer
 * (sec_fb0/1) in its own pixel format (sdif), and the streams processor shows
 * it wherever the primary pixel matches the chroma key — the driver fills the
 * movie rectangle in the primary with the key colour, so the whole rectangle
 * shows video while overlapping window chrome (non-key) shows through.  Without
 * this the primary's key-colour fill is all that reaches the screen (the solid
 * magenta window).
 *
 * Scope: an RGB secondary (KRGB-16 · RGB-16 · RGB-24 · XRGB-32) shown 1:1 over an
 * 8bpp primary (the ViRGE/DX 256-colour desktops koumei plays on, Win3.1 and
 * Win95).  YUV inputs, primary depths other than 8bpp, and DDA up/down-scaling
 * are not handled yet (the source is displayed at its native size); they no-op
 * rather than mis-render.
 */
/* DBG_CLASSES=OVL — why the overlay did or did not composite this frame.  The
 * secondary-stream path has several independent gates (primary depth, blend
 * mode, secondary pixel format, geometry), and a video that shows only the
 * colour key looks identical no matter which one bailed.  Print on CHANGE of
 * (reason, register set) so a steady state costs one line, not one per frame. */
static void ovl_diag(const char *why, const s3_mode_t *m)
{
    if (!debug_class_is_on(DBG_CLS_OVL)) return;   /* DBG_CLASSES=OVL */
    static const char *lwhy; static UINT32 lsig; static UINT32 rep;
    UINT32 sig = vs.s3.str_blend_ctrl ^ (vs.s3.str_sec_ctrl << 1) ^ vs.s3.str_chroma_ctrl
               ^ (vs.s3.str_sec_fb0 + vs.s3.str_sec_fb1) ^ (vs.s3.str_sec_stride << 3)
               ^ ((UINT32)vs.s3.str_sec_w << 8) ^ ((UINT32)vs.s3.str_sec_h << 20)
               ^ ((UINT32)vs.s3.str_sec_x << 4) ^ ((UINT32)vs.s3.str_sec_y << 16)
               ^ ((UINT32)m->bpp << 28) ^ vs.s3.str_buffer_ctrl;
    if (why == lwhy && sig == lsig) { rep++; return; }
    if (rep) serial_printf("[OVL]   ... x%d\n", (UINT64)rep);
    rep = 0; lwhy = why; lsig = sig;
    serial_printf("[OVL] t=%d %s | bpp=%d blend=%08x sec_ctrl=%08x chroma=%08x bufctrl=%08x "
                  "fb0=%06x fb1=%06x stride=%d wh=%dx%d xy=%d,%d\n",
                  (UINT64)pic_debug_tick(), why, (UINT64)m->bpp,
                  (UINT64)vs.s3.str_blend_ctrl, (UINT64)vs.s3.str_sec_ctrl,
                  (UINT64)vs.s3.str_chroma_ctrl, (UINT64)vs.s3.str_buffer_ctrl,
                  (UINT64)vs.s3.str_sec_fb0, (UINT64)vs.s3.str_sec_fb1,
                  (UINT64)vs.s3.str_sec_stride, (UINT64)vs.s3.str_sec_w,
                  (UINT64)vs.s3.str_sec_h, (UINT64)vs.s3.str_sec_x, (UINT64)vs.s3.str_sec_y);
}

/* 6-bit CLUT entry as the streams processor sees it: "Each color byte is padded
 * as required with low order zeros" (DB019-B §10.2.1, txt 4027-4029) — 63 is
 * FCh here, not the full-scale FFh the analog VGA path uses (vga_dac8). */
static inline UINT32 s3_str_clut8(UINT8 v)
{
    return vs.dac_shift ? ((UINT32)(v & 0x3F) << 2) : (UINT32)v;
}
static inline UINT32 s3_str_clut_rgb(UINT8 idx)
{
    return (s3_str_clut8(vs.pel.data[idx].red) << 16)
         | (s3_str_clut8(vs.pel.data[idx].green) << 8)
         |  s3_str_clut8(vs.pel.data[idx].blue);
}

/* RGB colour compare at CC precision (MM8184 bits 26-24: 000 = bit 7 only …
 * 111 = bits 7-0), per channel, DB019-B 14504-14512. */
static inline BOOLEAN s3_rgb_key_match(UINT32 rgb, UINT32 key, UINT32 cc)
{
    UINT32 m8 = (0xFF00u >> (cc + 1u)) & 0xFFu;
    UINT32 m  = (m8 << 16) | (m8 << 8) | m8;
    return (rgb & m) == (key & m);
}

static inline UINT32 s3_clamp8(INT32 v) { return v < 0 ? 0u : v > 255 ? 255u : (UINT32)v; }
static inline UINT32 s3_rgb(INT32 r, INT32 g, INT32 b)
{
    return (s3_clamp8(r) << 16) | (s3_clamp8(g) << 8) | s3_clamp8(b);
}

/* One secondary-stream pixel (source column sx of the row at `row`) as
 * 0x00RRGGBB.  `kbit` gets the KRGB-16 K bit (TRUE for formats without one).
 *
 * YUV/YCbCr: the spec names the formats and their input ranges but gives no
 * conversion coefficients and no byte layout (DB019-B 3836-3852, 14553-14563
 * — «스펙 침묵», virgestr reports them SILENT).  What we chose, and from where:
 *   · 4:2:2 byte order Y0 U Y1 V — the LPB writes captured video into the
 *     frame buffer in exactly that order (§11 Figure 11-13, 4782-4792), and
 *     that buffer is what the secondary stream displays.
 *   · YCbCr-16, "16 to 240 input range": ITU-R BT.601 studio swing.
 *   · YUV-16, "-128 to 127 input range": chroma as signed bytes, Y full range.
 *   · YUV 2:1:1: no hint at all — 86Box's layout U Y0 Y1 V Y2 Y3 and its
 *     studio-swing math, but with Cr/V driving RED (86Box's r/b arrays land in
 *     the blue/red bytes the other way round, putting Cr on blue). */
static UINT32 s3_sec_pixel(UINT32 row, UINT32 sx, UINT32 sdif, UINT32 memmask, BOOLEAN *kbit)
{
    const UINT8 *M = vs.memory;
    *kbit = TRUE;
    switch (sdif) {
    case 1: case 2: {                                   /* 4:2:2, 2 bytes/pixel */
        UINT32 a = row + (sx >> 1) * 4u;
        INT32 y = M[(a + ((sx & 1) ? 2u : 0u)) & memmask];
        INT32 u = M[(a + 1) & memmask], v = M[(a + 3) & memmask];
        if (sdif == 1) {                                /* YCbCr-16, BT.601 studio */
            INT32 c = 298 * (y - 16), d = u - 128, e = v - 128;
            return s3_rgb((c + 409 * e + 128) >> 8, (c - 100 * d - 208 * e + 128) >> 8,
                          (c + 516 * d + 128) >> 8);
        }
        INT32 su = (INT8)u, sv = (INT8)v;               /* YUV-16, signed chroma */
        return s3_rgb(y + ((359 * sv) >> 8), y - ((88 * su + 183 * sv) >> 8), y + ((454 * su) >> 8));
    }
    case 4: {                                           /* YUV 2:1:1, 6 bytes / 4 pixels */
        static const UINT8 yoff[4] = { 1, 2, 4, 5 };
        UINT32 a = row + (sx >> 2) * 6u;
        INT32 c = 298 * ((INT32)M[(a + yoff[sx & 3]) & memmask] - 16);
        INT32 d = (INT32)M[a & memmask] - 128, e = (INT32)M[(a + 3) & memmask] - 128;
        return s3_rgb((c + 409 * e + 128) >> 8, (c - 100 * d - 208 * e + 128) >> 8,
                      (c + 516 * d + 128) >> 8);
    }
    case 6: case 7: {                                   /* RGB-24 / XRGB-32, B,G,R[,X] */
        UINT32 a = row + sx * (sdif == 6 ? 3u : 4u);
        return (UINT32)M[a & memmask] | ((UINT32)M[(a + 1) & memmask] << 8)
             | ((UINT32)M[(a + 2) & memmask] << 16);
    }
    default: {                                          /* 3 KRGB-16 · 5 RGB-16 */
        UINT32 a = row + sx * 2u;
        UINT16 v = (UINT16)(M[a & memmask] | (M[(a + 1) & memmask] << 8));
        if (sdif == 3) { *kbit = (v & 0x8000u) != 0; return expand_555(v); }
        return expand_565(v);
    }
    }
}

static void s3_draw_overlay(surface_t *dst, const s3_mode_t *m)
{
    /* The streams processor composes only in streams mode (CR67 bits 3-2 = 11);
     * once the guest leaves it the secondary is gone (DB019-B 3916-3922). */
    if (!s3_streams_mode()) { ovl_diag("skip:streams-off", m); return; }
    /* Any primary format (MM8180 PSIDF: RGB-8 · KRGB-16 · RGB-16 · RGB-24 ·
     * XRGB-32, 14462-14470): the primary has already been converted to RGB-24
     * in drow (§10.2.1 4027-4029), which is what 000/010/011/110 compose with.
     * (virgestr p16_* · p32_*) */
    const UINT32 pbytes = (m->bpp == 8) ? 1u : (m->bpp <= 16) ? 2u : (m->bpp == 24) ? 3u : 4u;

    /* Compose mode, MM81A0 bits 26-24 (14675-14686): 000 secondary opaque on
     * primary · 001 primary opaque on top (secondary hidden) · 010 dissolve ·
     * 011 fade · 101 colour key on primary · 110 colour/chroma key on
     * secondary · 100/111 reserved. */
    UINT32 compose = (vs.s3.str_blend_ctrl >> 24) & 7;
    if (compose == 1) { ovl_diag("skip:primary-on-top", m); return; }
    if (compose == 4 || compose == 7) { ovl_diag("skip:blend-mode", m); return; }
    UINT32 kp = (vs.s3.str_blend_ctrl >> 10) & 7, ks = (vs.s3.str_blend_ctrl >> 2) & 7;

    /* SDIF (MM8190[26:24], DB019-B §20): 011 KRGB-16 · 101 RGB-16 · 110 RGB-24 ·
     * 111 XRGB-32.  The YUV/YCbCr inputs (001 · 010 · 100) are not decoded yet
     * (the spec gives no conversion coefficients).  Win95's ViRGE driver hands
     * Media Player RGB-24 (stride = 3 × width). */
    UINT32 sdif = (vs.s3.str_sec_ctrl >> 24) & 7;
    if (sdif == 0) { ovl_diag("skip:sdif-format", m); return; }   /* 000 reserved */

    /* Secondary buffer, MM81CC SBS (bits 2-1) with LIS (bit 4) for the two
     * LPB-paired codes (14797-14826): 00 FB0 · 01 FB1 · 10 FB-LIS · 11 FB-!LIS. */
    UINT32 sbs = (vs.s3.str_buffer_ctrl >> 1) & 3, lis = (vs.s3.str_buffer_ctrl >> 4) & 1;
    UINT32 use1 = (sbs == 1) || (sbs == 2 && lis) || (sbs == 3 && !lis);
    UINT32 sfb  = use1 ? vs.s3.str_sec_fb1 : vs.s3.str_sec_fb0;
    UINT32 sstr = vs.s3.str_sec_stride;
    UINT32 ow   = (UINT32)vs.s3.str_sec_w + 1;          /* display width  (=source, 1:1) */
    UINT32 oh   = (UINT32)vs.s3.str_sec_h;              /* display height (=source, 1:1) */
    /* Display origin = (sec_x - 1, sec_y - 1).  The streams window-START
     * registers carry POSITION + 1; the size register does not carry size - 1
     * consistently, which is why `ow` gets the +1 and `oh` does not.  Both are
     * measured, and the asymmetry is the DRIVER's, not ours:
     *
     *   [OVL] ... wh=319x240 xy=25,45      (DBG_CLASSES=OVL, koumei playback)
     *              ^^^ = 320-1  ^^^ = 240   ^^^^ = (24,44)+1
     *
     * ★CONFIRMED ACROSS CARDS, which is what makes this a decode and not a
     * fudge.  The same guest, the same Media Player window, the same clip, on
     * the CIRRUS path — which has its own register set and applies NO
     * correction at all (cirrus_draw_overlay reads region1size/wvs raw) —
     * lands on the identical rectangle:
     *
     *   ViRGE (this code, -1/-1)   x 24..343  y 44..283
     *   Cirrus (no correction)     x 24..343  y 44..283
     *   86Box Cirrus               x 24..343  y 44..283
     *
     * Two independent register semantics cannot agree by accident, so (24,44)
     * is the true origin.  86Box's ViRGE anchors at sec_x/sec_y and is
     * therefore one pixel right — the same fact seen from the other side.
     *
     * ★Do NOT "fix" the width/height asymmetry to match: `oh = sec_h + 1`
     * would draw a row the card does not.  And the 1px black frame just
     * outside the video (row 284, column 344) is the MCI video window's own
     * inner border — it is present on ALL THREE axes, so it is not a residue
     * of this correction. */
    UINT32 ox0  = vs.s3.str_sec_x ? vs.s3.str_sec_x - 1 : 0;
    UINT32 oy0  = vs.s3.str_sec_y ? vs.s3.str_sec_y - 1 : 0;
    if (!sfb || ow <= 1 || oh == 0 || sstr == 0) { ovl_diag("skip:geometry", m); return; }
    const UINT32 memmask = vs.memsize ? (vs.memsize - 1u) : 0u;
    ovl_diag("COMPOSITE", m);

    /* Keying, MM8184 (14484-14520): KC (bit 28) = 1 compares a colour key; 0
     * takes the KRGB-16 K bit where the keyed stream has one.  For an 8bpp
     * primary, bit 29 (ViRGE/DX, delta 1892-1899) picks an INDEX compare (1)
     * or a compare of the CLUT colour (0) at CC precision. */
    BOOLEAN kc     = (vs.s3.str_chroma_ctrl & (1u << 28)) != 0;
    BOOLEAN by_idx = (vs.s3.str_chroma_ctrl & (1u << 29)) != 0;
    UINT32  cc     = (vs.s3.str_chroma_ctrl >> 24) & 7;
    UINT32  key    = vs.s3.str_chroma_ctrl & 0xFFFFFFu;
    UINT32  kshift = cc ^ 7;

    /* Scaling DDAs (§10.2.3, Table 10-2; MM8190 bits 11-0 · MM8198 · MM81E0-81E8).
     * The registers are the spec's; the stepping rule is not stated (스펙 침묵)
     * and follows 86Box s3_virge_overlay_draw: per output sample acc += K1, and
     * when acc >= 0 the source advances and acc += K2 - K1.  At 1:1 with the
     * Table 10-2 values (or all zeros) it advances every sample.  K1 is bits
     * 10-0 and K2 bits 26-16 of MM8198 — the body text (14621/14630), not the
     * bit figure, which swaps them. */
    INT32 k1h = (INT32)(vs.s3.str_sec_filter & 0x7FFu);       if (k1h & 0x400)   k1h -= 0x800;
    INT32 k2h = (INT32)((vs.s3.str_sec_filter >> 16) & 0x7FFu); if (k2h & 0x400) k2h -= 0x800;
    INT32 hacc0 = (INT32)(vs.s3.str_sec_ctrl & 0xFFFu);       if (hacc0 & 0x800) hacc0 -= 0x1000;
    INT32 vacc = vs.s3.str_dda_v;
    UINT32 sy = 0;

    for (UINT32 oy = 0; oy < oh; oy++, vacc += vs.s3.str_k1_v) {
        if (oy) {                                     /* vertical step between rows */
            if (vacc >= 0) { vacc += vs.s3.str_k2_v - vs.s3.str_k1_v; sy++; }
        }
        UINT32 py = oy0 + oy;
        if (py >= m->yres) break;
        /* Every fetch is masked into VRAM (§display-wrap): the primary and the
         * secondary addresses are guest-programmed and run off the end of
         * memory exactly like the scan-out counter does. */
        const UINT32 vrow = sfb + sy * sstr;
        const UINT32 prow = m->start + py * m->stride;
        UINT32      *drow = dst->pixels + (UINTN)py * dst->stride;
        INT32  hacc = hacc0;
        UINT32 sx = 0;
        for (UINT32 ox = 0; ox < ow; ox++) {
            if (ox) {                                 /* horizontal step between samples */
                hacc += k1h;
                if (hacc >= 0) { hacc += k2h - k1h; sx++; }
            }
            UINT32 px = ox0 + ox;
            if (px >= m->xres) break;
            BOOLEAN kbit;
            UINT32 ps = s3_sec_pixel(vrow, sx, sdif, memmask, &kbit);
            UINT32 pp = drow[px];
            switch (compose) {
            case 0:                                   /* secondary opaque */
                drow[px] = ps;
                break;
            case 2: case 3: {                         /* dissolve / fade (14680-14681) */
                UINT32 kps = (compose == 2) ? 8u - kp : ks, out = 0;
                for (UINT32 sh = 0; sh <= 16; sh += 8) {
                    UINT32 c = (((pp >> sh) & 0xFF) * kp + ((ps >> sh) & 0xFF) * kps) / 8u;
                    out |= (c > 0xFF ? 0xFFu : c) << sh;
                }
                drow[px] = out;
                break;
            }
            case 5: {                                 /* key on primary */
                BOOLEAN show = TRUE;
                if (pbytes == 1) {
                    if (kc) {
                        UINT8 pidx = vs.memory[(prow + px) & memmask] & vs.pel.mask;
                        show = by_idx ? ((UINT32)(pidx >> kshift) == (UINT32)((key & 0xFF) >> kshift))
                                      : s3_rgb_key_match(s3_str_clut_rgb(pidx), key, cc);
                    }
                } else if (kc) {
                    show = s3_rgb_key_match(pp, key, cc);  /* the primary's RGB-24 */
                } else if (m->bpp == 15) {                /* KRGB-16 K bit: 0 = the other stream (14512-14516) */
                    show = (vs.memory[(prow + px * 2u + 1u) & memmask] & 0x80) == 0;
                }
                if (show) drow[px] = ps;
                break;
            }
            case 6: {                                 /* key on secondary: match → primary */
                BOOLEAN show_sec = kc ? !s3_rgb_key_match(ps, key, cc)
                                      : (sdif == 3 ? kbit : TRUE);
                if (show_sec) drow[px] = ps;
                break;
            }
            }
        }
    }
}

static void s3_flat_line(surface_t *dst, UINT32 gy, const s3_mode_t *m, UINT32 memmask, const UINT8 *vram);
void vga_render_s3(surface_t *dst)
{
    s3_mode_t m;
    if (!dst || !dst->pixels || !vs.memory) return;
    if (!s3_decode_mode(&m)) return;
    if (m.xres == 0 || m.yres == 0) return;
    if (m.xres > dst->w || m.yres > dst->h) return;   /* 수용 불가 */

    /* §display-wrap — the scan-out counter WRAPS; it does not run off the end of
     * memory, and it is not a reason to stop rendering.  A bound check stood here
     * ("start + yres*stride > memsize → give up"), which made a high start address
     * hand the frame to a DIFFERENT renderer: the row then came back with another
     * path's geometry.  The fuzz named it as soon as the perturbation set gained
     * this card's start-address extension — of 38 dims mismatches the single
     * strongest predictor was CR69 bit 4 (start bit 20: set 18% fail vs clear 4%)
     * and 36 of them were the two svga bases, i.e. exactly this path.  Cirrus had
     * the same clamp removed for the same reason (vga_render_cirrus §display-wrap).
     * Every fetch below is masked instead. */
    const UINT32 memmask = vs.memsize ? (vs.memsize - 1u) : 0u;

    surface_set_used(dst, m.xres, m.yres);

    /* §indexed-one-function — 8bpp is not an S3 renderer upstream either.
     * s3_recalctimings picks `svga_render_8bpp_highres` (vid_s3.c:4868), which is
     * `svga_render_indexed_gfx(svga, true, true)` — the same shared scan-out the
     * Cirrus packed path was converged onto on 07-29.  Going through it is what
     * puts the CRTC address function on this path: byte/word/dword mode and the
     * CRTC17 bit0/bit1 row-scan → MA13/MA14 substitutions, plus the split, the
     * preset row scan and the pel pan.  The flat walk below had none of them, and
     * the fuzz's frames showed exactly that — case 006's oracle paints four rows
     * and skips four (the substitution) where ours painted 256 solid.
     *
     * The STREAMS path keeps the flat walk: its base is the streams FB register,
     * not the CRTC start, so the address counter does not describe it. */
    if (m.bpp == 8 && !s3_streams_mode()) {
        vga_render_packed_svga8(dst, m.xres, m.yres, m.xsh ? FALSE : TRUE);   /* §s3-lowres */
        s3_draw_overlay(dst, &m);
        /* §edge-latch — as of this frame's top (86Box hwcursor_latch at
         * vc == vtotal) on the raster thread; live on the legacy path */
        vga_edge_s3_hwc_t h = { vs.s3.hwc_ena, vs.s3.hwc_xoff, vs.s3.hwc_yoff, 0,
                                vs.s3.hwc_x, vs.s3.hwc_y, vs.s3.hwc_addr,
                                vs.s3.hwc_fg_col, vs.s3.hwc_bg_col };
        (void)vga_raster_edge(VGA_EDGE_S3_HWC, &h, sizeof h);
        vs.s3.hwcl_ena    = h.ena;
        vs.s3.hwcl_x      = h.x;
        vs.s3.hwcl_y      = h.y;
        vs.s3.hwcl_xoff   = h.xoff;
        vs.s3.hwcl_yoff   = h.yoff;
        vs.s3.hwcl_addr   = h.addr;
        vs.s3.hwcl_fg_col = h.fg;
        vs.s3.hwcl_bg_col = h.bg;
        s3_draw_hwcursor(dst, m.xres, m.yres, m.bpp);
        surface_dirty_mark(dst, 0, m.yres);
        return;
    }

    /* One row at a time through the raster arm's converter (§flat-fast): 24 bpp
     * is 86Box svga_render_24bpp_highres (byte0=B, byte1=G, byte2=R — the
     * s3virge.drv «16.7M» is color-format=24), 32 bpp its 32bpp_highres (the
     * same order, byte3 discarded; ★render_vbe_32bpp, the VBE/LFB path, uses
     * the opposite order and is left alone — no driver exercises it yet), the
     * fetch wraps per byte at the display mask (§display-wrap). */
    for (UINT32 gy = 0; gy < m.yres; gy++)
        s3_flat_line(dst, gy, &m, memmask, vs.memory);
    s3_draw_overlay(dst, &m);

    /* Latch the cursor block as a SET, once per frame, immediately before
     * compositing it — 86Box does the same at vid_svga.c:1670.  The registers
     * are 16-bit pairs written a byte at a time and the Win3.1 driver rewrites
     * them constantly, so reading them live from the render thread can catch a
     * half-updated address or position. */
    vs.s3.hwcl_ena    = vs.s3.hwc_ena;
    vs.s3.hwcl_x      = vs.s3.hwc_x;
    vs.s3.hwcl_y      = vs.s3.hwc_y;
    vs.s3.hwcl_xoff   = vs.s3.hwc_xoff;
    vs.s3.hwcl_yoff   = vs.s3.hwc_yoff;
    vs.s3.hwcl_addr   = vs.s3.hwc_addr;
    vs.s3.hwcl_fg_col = vs.s3.hwc_fg_col;
    vs.s3.hwcl_bg_col = vs.s3.hwc_bg_col;

    s3_draw_hwcursor(dst, m.xres, m.yres, m.bpp);
    surface_dirty_mark(dst, 0, m.yres);
}

/* ================================================================== */
/* 3dfx Voodoo3 / Banshee desktop (DESIGN-P4-CLASS §4 V2)              */
/* ================================================================== */
/* With vgaInit0 b12 «extended shift out» the picture is the video processor's
 * desktop surface: vidDesktopStartAddr, a stride, and a pixel format from
 * vidProcCfg — not the VGA shifter (86Box banshee_recalctimings: render =
 * svga_render_{8,16,24,32}bpp_highres from memaddr_latch = start/4 and
 * rowoffset = stride/8, or banshee_render_16bpp_tiled).  The raster is still
 * the CRTC's: width = display-enable end (CR01 + CR1A b2) in character clocks of
 * 8 dots (16 with SR01 b3) — doubled in 2X mode — and height = vertical display
 * end (+ CR1B b2).  HALF_MODE shows each memory row twice.
 * Drawn a whole frame at a time (no line split yet — §raster arms are S3/Cirrus). */
#include "guest/vga/banshee.h"
static UINT32 bns_lut(UINT32 c565, UINT32 vidproc)
{
    /* 16 bpp through the CLUT unless bypassed (86Box lut_map: !DESKTOP_CLUT_BYPASS && bpp < 24),
     * each channel indexing its own component; CLUT_SEL picks the second table. */
    UINT32 off = (vidproc & BANSHEE_DESK_CLUT_SEL) ? 256u : 0u;
    UINT32 r8 = (c565 & 0xf800u) >> 8, g8 = (c565 & 0x07e0u) >> 3, b8 = (c565 & 0x001fu) << 3;
    return (banshee_clut(off + r8) & 0xff0000u) | (banshee_clut(off + g8) & 0x00ff00u) |
           (banshee_clut(off + b8) & 0x0000ffu);
}

static void bns_draw_cursor(surface_t *dst, const banshee_desktop_t *d, UINT32 w, UINT32 h)
{
    if (!(d->vidproc & BANSHEE_HWCURSOR_ENA)) return;
    INT32 cx = (INT32)(d->cur_loc & 0x7ffu) - 64, cy = (INT32)((d->cur_loc >> 16) & 0x7ffu) - 64;
    UINT32 addr = d->cur_pat & 0xfffff0u, yoff = 0;
    if (cy < 0) { yoff = (UINT32)(-cy); cy = 0; }
    addr += yoff * 16u;
    const UINT32 mask = vs.memsize - 1u;
    const BOOLEAN x11 = (d->vidproc & BANSHEE_CURSOR_X11) != 0;
    for (UINT32 ry = yoff; ry < 64u; ry++, addr += 16u) {
        UINT32 y = (UINT32)cy + (ry - yoff);
        if (y >= h) break;
        UINT32 *row = dst->pixels + (UINTN)y * dst->stride;
        for (UINT32 px = 0; px < 64u; px++) {
            INT32 x = cx + (INT32)px;
            if (x < 0 || (UINT32)x >= w) continue;
            UINT32 bit = 7u - (px & 7u);
            UINT32 p0 = (vs.memory[(addr + (px >> 3)) & mask] >> bit) & 1u;
            UINT32 p1 = (vs.memory[(addr + 8u + (px >> 3)) & mask] >> bit) & 1u;
            if (x11) { if (p0) row[x] = (p1 ? d->cur_c1 : d->cur_c0) & 0xffffffu; }
            else if (!p0) row[x] = (p1 ? d->cur_c1 : d->cur_c0) & 0xffffffu;
            else if (p1) row[x] ^= 0xffffffu;
        }
    }
}

/* ================================================================== */
/* §banshee-ovl — the overlay surface over the desktop (V4)            */
/* ================================================================== */
/* The overlay is where 3D is seen: Glide / D3D render into a back buffer and the swap at vertical retrace
 * points the overlay at it (86Box banshee_overlay_draw · V3 spec §11.1.3 · §11.1.15-24).  Per screen line
 * of the window: fetch the source row (565 · YUYV · UYVY, linear or tiled), optionally scale (0.20 steps,
 * point or bilinear), and put each pixel where the chroma key lets the overlay through.
 *   Written from the spec where 86Box departs from it (each is a line of its own, not a «fix» of 86Box):
 *   - the chroma key compares like with like (spec §11.1.15: blue 4:0 · green · red) — 86Box compares the
 *     desktop's low field with the key's high field (r/b crossed) and reads 24/32 bpp bytes as R,G,B;
 *   - YUV is produced as 0x00RRGGBB — 86Box packs it as r | g<<8 | b<<16 (red and blue crossed on screen);
 *   - the initial offsets (vidOverlayDudxOffset · DvdyOffset) are used — 86Box ignores them;
 *   - the full-screen overlay still has the desktop under it for the key — 86Box skips the desktop then.
 *   Like 86Box with its «screen filter» off (the default): filter modes 01/10 (dither-subtract box / 4x1
 *   tap, «for 3D only») sample as point.  YUV411 (100) is not drawn (86Box: fatal). */
static UINT32 bns_ovl_565(UINT32 c, UINT32 vidproc)
{
    if (vidproc & BANSHEE_OVL_CLUT_BYPASS) return expand_565(c);
    UINT32 off = (vidproc & BANSHEE_OVL_CLUT_SEL) ? 256u : 0u;
    UINT32 r8 = (c & 0xf800u) >> 8, g8 = (c & 0x07e0u) >> 3, b8 = (c & 0x001fu) << 3;
    return (banshee_clut(off + r8) & 0xff0000u) | (banshee_clut(off + g8) & 0x00ff00u) |
           (banshee_clut(off + b8) & 0x0000ffu);
}
static inline UINT32 bns_clamp8(int v) { return v < 0 ? 0u : v > 255 ? 255u : (UINT32)v; }
static inline UINT32 bns_yuv(int y, int cb, int cr)
{
    int dr = (359 * cr) >> 8, dg = (88 * cb + 183 * cr) >> 8, db = (453 * cb) >> 8;   /* 86Box DECODE_YUYV422 */
    return (bns_clamp8(y + dr) << 16) | (bns_clamp8(y - dg) << 8) | bns_clamp8(y + db);
}
/* Byte c of source row `row` (spec: tiled = 128-byte x 32-row tiles, pitch = one band). */
static inline UINT32 bns_ovl_byte_addr(const banshee_overlay_t *o, BOOLEAN tiled, UINT32 row, UINT32 c)
{
    if (!tiled) return o->addr + row * o->pitch + c;
    return o->addr + (row & 31u) * 128u + (row >> 5) * o->pitch + (c & 127u) + (c >> 7) * 4096u;
}
/* One source row → 0x00RRGGBB pixels; returns how many. */
static UINT32 bns_ovl_fetch(const banshee_overlay_t *o, UINT32 vidproc, UINT32 row, UINT32 *out, UINT32 cap)
{
    const UINT32 mask = vs.memsize - 1u;
    const BOOLEAN tiled = (vidproc & BANSHEE_OVL_TILE) != 0;
    const UINT8 *m = vs.memory;
    UINT32 n = 0;
    switch (o->fmt) {
    case 1: case 7:                                    /* RGB565 (undithered · dithered) */
        for (UINT32 c = 0; c < o->src_bytes && n < cap; c += 2u) {
            UINT32 a = bns_ovl_byte_addr(o, tiled, row, c);
            out[n++] = bns_ovl_565(m[a & mask] | ((UINT32)m[(a + 1u) & mask] << 8), vidproc);
        }
        return n;
    case 5: case 6:                                    /* YUYV422 · UYVY422 */
        for (UINT32 c = 0; c < o->src_bytes && n + 1u < cap; c += 4u) {
            UINT8 b[4];
            for (UINT32 k = 0; k < 4u; k++) b[k] = m[bns_ovl_byte_addr(o, tiled, row, c + k) & mask];
            int y1, y2, cr, cb;
            if (o->fmt == 5) { y1 = b[0]; cr = b[1] - 0x80; y2 = b[2]; cb = b[3] - 0x80; }   /* 86Box: byte 1 = Cr */
            else             { cr = b[0] - 0x80; y1 = b[1]; cb = b[2] - 0x80; y2 = b[3]; }
            out[n++] = bns_yuv(y1, cb, cr);
            out[n++] = bns_yuv(y2, cb, cr);
        }
        return n;
    default: return 0;                                 /* reserved · YUV411 */
    }
}
/* The desktop pixel under screen (x, y) in the desktop's own format (8: index · 16: 565 · 24/32: 0xRRGGBB). */
static UINT32 bns_desk_raw(const banshee_desktop_t *d, UINT32 x, UINT32 y)
{
    const UINT32 mask = vs.memsize - 1u;
    const UINT8 *m = vs.memory;
    UINT32 my = (d->vidproc & BANSHEE_HALF_MODE) ? y >> 1 : y;
    if ((d->vidproc & BANSHEE_DESK_TILE) && d->bpp == 16) {
        UINT32 o = d->start + (my & 31u) * 128u + (my >> 5) * d->stride + (x >> 6) * 4096u + (x & 63u) * 2u;
        return m[o & mask] | ((UINT32)m[(o + 1u) & mask] << 8);
    }
    UINT32 o = d->start + my * d->stride + x * (d->bpp >> 3);
    switch (d->bpp) {
    case 8:  return m[o & mask];
    case 16: return m[o & mask] | ((UINT32)m[(o + 1u) & mask] << 8);
    default: return m[o & mask] | ((UINT32)m[(o + 1u) & mask] << 8) | ((UINT32)m[(o + 2u) & mask] << 16);
    }
}
/* Does the overlay show at (x, y)?  Spec §11.1.3 b5/b6: the desktop is transparent where its colour is in
 * [vidChromaKeyMin, vidChromaKeyMax] (b6 inverts); with the key off the overlay always shows. */
static BOOLEAN bns_ovl_through(const banshee_desktop_t *d, const banshee_overlay_t *o, UINT32 x, UINT32 y)
{
    if (!(d->vidproc & BANSHEE_CHROMA_ENA)) return TRUE;
    UINT32 p = bns_desk_raw(d, x, y), lo = o->ckey_min, hi = o->ckey_max;
    BOOLEAN in;
#define BNS_FIELD(sh, mk) ((((p >> (sh)) & (mk)) >= ((lo >> (sh)) & (mk))) && (((p >> (sh)) & (mk)) <= ((hi >> (sh)) & (mk))))
    if (d->bpp == 8)       in = BNS_FIELD(0, 0xffu);
    else if (d->bpp == 16) in = BNS_FIELD(11, 0x1fu) && BNS_FIELD(5, 0x3fu) && BNS_FIELD(0, 0x1fu);
    else                   in = BNS_FIELD(16, 0xffu) && BNS_FIELD(8, 0xffu) && BNS_FIELD(0, 0xffu);
#undef BNS_FIELD
    if (d->vidproc & BANSHEE_CHROMA_INVERT) in = !in;
    return in;
}
static inline UINT32 bns_lerp(UINT32 a, UINT32 b, UINT32 f)    /* f = 0..0x10000 toward b, per channel */
{
    UINT32 r = 0;
    for (UINT32 sh = 0; sh < 24u; sh += 8u) {
        UINT32 ca = (a >> sh) & 0xffu, cb = (b >> sh) & 0xffu;
        r |= (((ca * (0x10000u - f) + cb * f) >> 16) & 0xffu) << sh;
    }
    return r;
}
static void bns_draw_overlay(surface_t *dst, const banshee_desktop_t *d, UINT32 w, UINT32 h)
{
    banshee_overlay_t o;
    banshee_overlay(&o);
    if (!o.on || o.x >= w || o.y >= h || !o.src_bytes) return;
    enum { CAP = 4097 };                                /* 13-bit byte count → at most 4096 pixels, +1 for the right tap */
    UINT32 r0[CAP], r1[CAP];
    const UINT32 vp = d->vidproc;
    const BOOLEAN hs = (vp & BANSHEE_OVL_HSCALE) != 0, vsc = (vp & BANSHEE_OVL_VSCALE) != 0;
    const BOOLEAN bil = (vp & BANSHEE_OVL_FILTER_BILIN) == BANSHEE_OVL_FILTER_BILIN;
    const UINT32 ow = (o.x + o.w > w) ? w - o.x : o.w;
    const UINT32 oh = (o.y + o.h > h) ? h - o.y : o.h;
    UINT32 sy = o.dvdy0;
    for (UINT32 i = 0; i < oh; i++, sy += vsc ? o.dvdy : (1u << 20)) {
        const UINT32 gy = o.y + i, row = sy >> 20;
        UINT32 n0 = bns_ovl_fetch(&o, vp, row, r0, CAP - 1u);
        if (!n0) continue;
        r0[n0] = r0[n0 - 1u];                           /* the right tap past the end repeats the last pixel */
        UINT32 n1 = 0, fy = 0;
        if (bil) {
            n1 = bns_ovl_fetch(&o, vp, row + 1u, r1, CAP - 1u);
            if (n1) r1[n1] = r1[n1 - 1u];
            fy = (sy & 0xfffffu) >> 4;
        }
        UINT32 *out = dst->pixels + (UINTN)gy * dst->stride + o.x;
        UINT32 sx = hs ? o.dudx0 : 0u;
        for (UINT32 x = 0; x < ow; x++, sx += hs ? o.dudx : 0u) {
            UINT32 ix = hs ? sx >> 20 : x;
            if (ix >= n0) ix = n0 - 1u;
            UINT32 px = r0[ix];
            if (bil && n1) {
                UINT32 ix1 = ix < n1 ? ix : n1 - 1u;
                if (hs) {
                    UINT32 fx = (sx & 0xfffffu) >> 4;
                    px = bns_lerp(bns_lerp(r0[ix], r0[ix + 1u], fx), bns_lerp(r1[ix1], r1[ix1 + 1u], fx), fy);
                } else px = bns_lerp(px, r1[ix1], fy);
            }
            if (bns_ovl_through(d, &o, o.x + x, gy)) out[x] = px;
        }
    }
}

static void bns_render_fast(surface_t *dst);
/* §bns-fast (V5) — the frame; the reference below stays for the doubled 320-wide mode only. */
void vga_render_banshee(surface_t *dst) { bns_render_fast(dst); }
static void bns_render_ref(surface_t *dst)
{
    if (!dst || !dst->pixels || !vs.memory || !vs.memsize) return;
    banshee_desktop_t d;
    banshee_desktop(&d);
    const UINT8  sr01  = vs.sequencer.reg1;
    UINT32 chars = ((UINT32)vs.CRTC.reg[0x01] | ((banshee_ovf_h() & 0x02) ? 0x100u : 0u)) + 1u;
    UINT32 w = chars * ((sr01 & 0x08) ? 16u : 8u) * ((d.vidproc & BANSHEE_2X_MODE) ? 2u : 1u);
    UINT32 h = vga_vdisplay_end();
    UINT32 sh = 0;
    if (w == 320u && h >= 400u) { w = 640u; sh = 1; }      /* 86Box svga «320 and >= 400 lines» low-res */
    if (!w || !h || w > dst->w || h > dst->h) return;
    surface_set_used(dst, w, h);
    const UINT32 mask = vs.memsize - 1u;
    const BOOLEAN half = (d.vidproc & BANSHEE_HALF_MODE) != 0;
    const BOOLEAN lut16 = d.bpp == 16 && !(d.vidproc & BANSHEE_DESK_CLUT_BYPASS);
    for (UINT32 gy = 0; gy < h; gy++) {
        UINT32 my  = half ? gy >> 1 : gy;
        UINT32 *row = dst->pixels + (UINTN)gy * dst->stride;
        if ((d.vidproc & BANSHEE_DESK_TILE) && d.bpp == 16) {
            /* 86Box banshee_render_16bpp_tiled: 128-byte x 32-row tiles, 64 pixels a tile */
            UINT32 a = d.start + (my & 31u) * 128u + (my >> 5) * d.stride;
            for (UINT32 x = 0; x < w; x++) {
                UINT32 sx = x >> sh;
                UINT32 o  = a + (sx >> 6) * 4096u + (sx & 63u) * 2u;
                UINT32 c  = vs.memory[o & mask] | ((UINT32)vs.memory[(o + 1u) & mask] << 8);
                row[x] = lut16 ? bns_lut(c, d.vidproc) : expand_565(c);
            }
            continue;
        }
        UINT32 base = d.start + my * d.stride;
        flat_line(row, w, d.bpp, sh, vs.memory, base, mask, d.bpp == 8 ? banshee_clut_table() : NULL, 0);   /* 86Box: pallook */
        if (lut16)
            for (UINT32 x = 0; x < w; x++) {
                UINT32 o = base + (x >> sh) * 2u;
                row[x] = bns_lut(vs.memory[o & mask] | ((UINT32)vs.memory[(o + 1u) & mask] << 8), d.vidproc);
            }
    }
    if (!sh) bns_draw_overlay(dst, &d, w, h);           /* §banshee-ovl — the 320-wide doubled mode never carries one */
    bns_draw_cursor(dst, &d, w, h);
    surface_dirty_mark(dst, 0, h);
}


/* ---- §bns-fast — the same picture, a table per channel instead of three CLUT calls per pixel ----
 * 565 → 0x00RRGGBB as r[c>>11] | g[(c>>5)&63] | b[c&31]: with the CLUT each channel indexes its own
 * component (bns_lut), bypassed it is expand_565's zero fill — both are per-channel, so three small
 * tables built once a frame give the same value. */
typedef struct { UINT32 r[32], g[64], b[32]; } bns_t565_t;
static void bns_t565_build(bns_t565_t *t, BOOLEAN lut, UINT32 off)
{
    const UINT32 *c = banshee_clut_table();
    for (UINT32 i = 0; i < 32; i++) {
        t->r[i] = lut ? (c[(off + (i << 3)) & 511] & 0xff0000u) : (i << 3) << 16;
        t->b[i] = lut ? (c[(off + (i << 3)) & 511] & 0x0000ffu) : (i << 3);
    }
    for (UINT32 i = 0; i < 64; i++)
        t->g[i] = lut ? (c[(off + (i << 2)) & 511] & 0x00ff00u) : (i << 2) << 8;
}
static inline UINT32 bns_565t(const bns_t565_t *t, UINT32 c) { return t->r[c >> 11] | t->g[(c >> 5) & 63u] | t->b[c & 31u]; }

/* One tiled 16 bpp row: 64 pixels a tile (128 bytes), the tile row a contiguous run unless it wraps VRAM. */
static void bns_tiled_row(UINT32 *row, UINT32 w, UINT32 a, const bns_t565_t *t)
{
    const UINT32 mask = vs.memsize - 1u;
    for (UINT32 x0 = 0; x0 < w; x0 += 64u) {
        UINT32 n = w - x0 < 64u ? w - x0 : 64u;
        UINT32 o = (a + (x0 >> 6) * 4096u) & mask;
        if (o + n * 2u <= vs.memsize) {
            const UINT16 *p = (const UINT16 *)(const void *)(vs.memory + o);
            for (UINT32 i = 0; i < n; i++) row[x0 + i] = bns_565t(t, p[i]);
        } else
            for (UINT32 i = 0; i < n; i++) {
                UINT32 q = o + i * 2u;
                row[x0 + i] = bns_565t(t, vs.memory[q & mask] | ((UINT32)vs.memory[(q + 1u) & mask] << 8));
            }
    }
}
/* One linear 16 bpp row */
static void bns_lin16_row(UINT32 *row, UINT32 w, UINT32 base, const bns_t565_t *t)
{
    const UINT32 mask = vs.memsize - 1u, o = base & mask;
    if (o + w * 2u <= vs.memsize) {
        const UINT16 *p = (const UINT16 *)(const void *)(vs.memory + o);
        for (UINT32 x = 0; x < w; x++) row[x] = bns_565t(t, p[x]);
        return;
    }
    for (UINT32 x = 0; x < w; x++) {
        UINT32 q = o + x * 2u;
        row[x] = bns_565t(t, vs.memory[q & mask] | ((UINT32)vs.memory[(q + 1u) & mask] << 8));
    }
}

/* The overlay's common 3D case — RGB565, no scaling, point sampling, no chroma key: each window row is
 * the source row's first `ow` pixels (the last repeated past the fetch width, as bns_draw_overlay). */
static BOOLEAN bns_overlay_fast(surface_t *dst, const banshee_desktop_t *d, const banshee_overlay_t *o, UINT32 w, UINT32 h)
{
    const UINT32 vp = d->vidproc;
    if ((o->fmt != 1 && o->fmt != 7) || (vp & (BANSHEE_OVL_HSCALE | BANSHEE_CHROMA_ENA))) return FALSE;
    if ((vp & BANSHEE_OVL_FILTER_BILIN) == BANSHEE_OVL_FILTER_BILIN) return FALSE;
    bns_t565_t t;
    bns_t565_build(&t, !(vp & BANSHEE_OVL_CLUT_BYPASS), (vp & BANSHEE_OVL_CLUT_SEL) ? 256u : 0u);
    const BOOLEAN tiled = (vp & BANSHEE_OVL_TILE) != 0, vsc = (vp & BANSHEE_OVL_VSCALE) != 0;
    const UINT32 ow = (o->x + o->w > w) ? w - o->x : o->w;
    const UINT32 oh = (o->y + o->h > h) ? h - o->y : o->h;
    const UINT32 n0 = (o->src_bytes + 1u) >> 1;            /* pixels fetched per row (bns_ovl_fetch) */
    if (!n0) return TRUE;
    const UINT32 nw = ow < n0 ? ow : n0;
    UINT32 sy = o->dvdy0;
    for (UINT32 i = 0; i < oh; i++, sy += vsc ? o->dvdy : (1u << 20)) {
        const UINT32 row = sy >> 20;
        UINT32 *out = dst->pixels + (UINTN)(o->y + i) * dst->stride + o->x;
        if (tiled) bns_tiled_row(out, nw, o->addr + (row & 31u) * 128u + (row >> 5) * o->pitch, &t);
        else       bns_lin16_row(out, nw, o->addr + row * o->pitch, &t);
        for (UINT32 x = nw; x < ow; x++) out[x] = out[nw - 1u];
    }
    return TRUE;
}

static void bns_render_fast(surface_t *dst)
{
    if (!dst || !dst->pixels || !vs.memory || !vs.memsize) return;
    banshee_desktop_t d;
    banshee_desktop(&d);
    const UINT8  sr01  = vs.sequencer.reg1;
    UINT32 chars = ((UINT32)vs.CRTC.reg[0x01] | ((banshee_ovf_h() & 0x02) ? 0x100u : 0u)) + 1u;
    UINT32 w = chars * ((sr01 & 0x08) ? 16u : 8u) * ((d.vidproc & BANSHEE_2X_MODE) ? 2u : 1u);
    UINT32 h = vga_vdisplay_end();
    if (w == 320u && h >= 400u) { bns_render_ref(dst); return; }   /* the doubled low-res mode: reference path */
    if (!w || !h || w > dst->w || h > dst->h) return;
    surface_set_used(dst, w, h);
    banshee_overlay_t o;
    banshee_overlay(&o);
    /* A full-screen overlay with the key off hides every desktop pixel (86Box renders no desktop then). */
    const BOOLEAN ovl_ok = o.on && o.src_bytes && (o.fmt == 1 || o.fmt == 7 || o.fmt == 5 || o.fmt == 6);
    const BOOLEAN hide = ovl_ok && !o.x && !o.y && o.w >= w && o.h >= h && !(d.vidproc & BANSHEE_CHROMA_ENA);
    if (!hide) {
        const UINT32 mask = vs.memsize - 1u;
        const BOOLEAN half = (d.vidproc & BANSHEE_HALF_MODE) != 0;
        bns_t565_t t;
        if (d.bpp == 16) bns_t565_build(&t, !(d.vidproc & BANSHEE_DESK_CLUT_BYPASS), (d.vidproc & BANSHEE_DESK_CLUT_SEL) ? 256u : 0u);
        for (UINT32 gy = 0; gy < h; gy++) {
            UINT32 my  = half ? gy >> 1 : gy;
            UINT32 *row = dst->pixels + (UINTN)gy * dst->stride;
            if (d.bpp == 16 && (d.vidproc & BANSHEE_DESK_TILE))
                bns_tiled_row(row, w, d.start + (my & 31u) * 128u + (my >> 5) * d.stride, &t);
            else if (d.bpp == 16)
                bns_lin16_row(row, w, d.start + my * d.stride, &t);
            else
                flat_line(row, w, d.bpp, 0, vs.memory, d.start + my * d.stride, mask, d.bpp == 8 ? banshee_clut_table() : NULL, 0);
        }
    }
    if (ovl_ok && o.x < w && o.y < h && !bns_overlay_fast(dst, &d, &o, w, h))
        bns_draw_overlay(dst, &d, w, h);
    bns_draw_cursor(dst, &d, w, h);
    surface_dirty_mark(dst, 0, h);
}

/* ================================================================== */
/* §raster-s3-svga — vga_render_s3 one scanline at a time              */
/* ================================================================== */
/* The same decode as vga_render_s3 above, split at its frame loop.  The
 * 8bpp enhanced (non-streams) mode is the shared indexed scan-out and goes
 * through the indexed line renderer with this arm's width / height (highres,
 * combine8, as vga_render_packed_svga8 called it).  Everything else is the
 * flat `start + gy*stride` fetch, per line: 15/16/24/32bpp enhanced, and the
 * streams primary at any depth (its base is the streams FB register, not the
 * CRTC start — read at the frame top like the rest of the geometry).  The
 * enhanced start is the raster's retrace latch (ma_latch carries the S3
 * ma_ext bits — cirrus_start_latch), which is what vga_effective_scroll gave
 * the frame-at-once path on the raster thread.  The secondary-stream overlay
 * and the hardware cursor go on after the lines (vga_s3_raster_finish), the
 * cursor block from the frame-top edge as the 8bpp path already did. */
static struct { s3_mode_t m; UINT32 memmask; BOOLEAN flat; } s_s3r;

BOOLEAN vga_s3_raster_prepare(surface_t *dst, UINT32 ma_latch, UINT8 pan,
                              UINT32 *w_out, UINT32 *h_out, BOOLEAN *indexed8)
{
    s3_mode_t m;
    if (!dst || !dst->pixels || !vs.memory) return FALSE;
    if (!s3_decode_mode(&m)) return FALSE;
    if (m.xres == 0 || m.yres == 0) return FALSE;
    if (m.xres > dst->w || m.yres > dst->h) return FALSE;
    surface_set_used(dst, m.xres, m.yres);
    *w_out = m.xres; *h_out = m.yres;

    BOOLEAN streams = s3_streams_mode();
    if (!streams) m.start = ma_latch * 4u;          /* the retrace latch, as the indexed arm's */
    else { UINT32 b; if (vga_raster_edge(VGA_EDGE_S3_STR_SA, &b, sizeof b)) m.start = b; }   /* §str-sa-latch */
    s_s3r.m = m;
    s_s3r.memmask = vs.memsize ? (vs.memsize - 1u) : 0u;
    if (m.bpp == 8 && !streams) {
        vga_indexed_raster_prepare_8bpp(m.xres, m.yres, ma_latch, m.xsh ? FALSE : TRUE, pan);   /* §s3-lowres */
        s_s3r.flat = FALSE; *indexed8 = TRUE;
        return TRUE;
    }
    s_s3r.flat = TRUE; *indexed8 = FALSE;
    return TRUE;
}

/* §retrace-freeze — the VRAM bytes row gy reads: [start, start + bytes), each & mask */
BOOLEAN vga_s3_line_span(UINT32 gy, UINT32 *start, UINT32 *bytes, UINT32 *mask)
{
    const s3_mode_t *m = &s_s3r.m;
    if (!s_s3r.flat || gy >= m->yres) return FALSE;
    *start = m->start + ((gy >> m->rep) / m->yrep) * m->stride;   /* §s3-lowres */
    *bytes = (m->xres >> m->xsh) * (m->bpp == 32 ? 4u : m->bpp == 24 ? 3u : m->bpp == 8 ? 1u : 2u);
    *mask  = s_s3r.memmask;
    return TRUE;
}

static void s3_flat_line(surface_t *dst, UINT32 gy, const s3_mode_t *m, UINT32 memmask, const UINT8 *vram);
void vga_s3_raster_line(surface_t *dst, UINT32 gy)
{
    if (!s_s3r.flat || gy >= s_s3r.m.yres) return;
    s3_flat_line(dst, gy, &s_s3r.m, s_s3r.memmask, VGA_SCAN_MEM());   /* §retrace-freeze */
}

/* §band-snap (vga_raster.h) — the vCPU fixes a row's geometry and bytes at the
 * band instant; the walk converts from that record.  Flat arms only (the same
 * set §retrace-freeze covers): FALSE for the indexed 8 bpp arm and for a card
 * that is not in S3 SVGA. */
typedef struct { s3_mode_t m; UINT32 memmask; } s3_snap_geom_t;
_Static_assert(sizeof(s3_snap_geom_t) <= VGA_SNAP_GEOM_BYTES, "§band-snap: geometry record");
BOOLEAN vga_s3_snap_geom(void *out, UINT32 ma_latch, const UINT32 *str_latch)
{
    s3_snap_geom_t *g = (s3_snap_geom_t *)out;
    if (!vs.memory || !vs.memsize || !vga_s3_svga_active()) return FALSE;
    if (!s3_decode_mode(&g->m) || !g->m.xres || !g->m.yres) return FALSE;
    BOOLEAN streams = s3_streams_mode();
    if (!streams) g->m.start = ma_latch * 4u;         /* the frame's latched start, as vga_s3_raster_prepare */
    else if (str_latch) g->m.start = *str_latch;      /* §str-sa-latch */
    if (g->m.bpp == 8 && !streams) return FALSE;      /* indexed arm */
    g->memmask = vs.memsize - 1u;
    return TRUE;
}
/* §band-split — would vga_s3_snap_geom accept this mode?  (frame-top check, live registers) */
BOOLEAN vga_s3_snap_capable(void)
{
    s3_mode_t m;
    if (!vs.memory || !vs.memsize || !vga_s3_svga_active()) return FALSE;
    if (!s3_decode_mode(&m) || !m.xres || !m.yres) return FALSE;
    return !(m.bpp == 8 && !s3_streams_mode());
}
BOOLEAN vga_s3_snap_row(const void *geom, UINT32 gy, UINT32 *start, UINT32 *bytes, UINT32 *mask)
{
    const s3_snap_geom_t *g = (const s3_snap_geom_t *)geom;
    const s3_mode_t *m = &g->m;
    if (gy >= m->yres) return FALSE;
    *start = m->start + ((gy >> m->rep) / m->yrep) * m->stride;
    *bytes = (m->xres >> m->xsh) * (m->bpp == 32 ? 4u : m->bpp == 24 ? 3u : m->bpp == 8 ? 1u : 2u);
    *mask  = g->memmask;
    return TRUE;
}
void vga_s3_snap_dims(const void *geom, UINT32 *w, UINT32 *h)
{ const s3_snap_geom_t *g = (const s3_snap_geom_t *)geom; *w = g->m.xres; *h = g->m.yres; }
void vga_s3_raster_line_snap(surface_t *dst, UINT32 gy, const void *geom, const UINT8 *mem)
{
    const s3_snap_geom_t *g = (const s3_snap_geom_t *)geom;
    if (gy >= g->m.yres) return;
    s3_flat_line(dst, gy, &g->m, g->memmask, mem);
}

static void s3_flat_line(surface_t *dst, UINT32 gy, const s3_mode_t *m, UINT32 memmask, const UINT8 *vram)
{
    UINT32  sbase = m->start + ((gy >> m->rep) / m->yrep) * m->stride;   /* §s3-lowres */
    UINT32 *row   = dst->pixels + (UINTN)gy * dst->stride;
    const UINT32 fmt = (m->bpp == 15 || m->bpp == 16 || m->bpp == 24 || m->bpp == 32) ? m->bpp : 8u;
    /* 8: streams primary CLUT, §10.2.1 low-order zero pad (§pal256 kind 1) */
    flat_line(row, m->xres, fmt, m->xsh + m->rep, vram, sbase, memmask,
              fmt == 8 ? vga_pal256(1u) : NULL, 0);   /* §flat-fast */
}

void vga_s3_raster_finish(surface_t *dst)
{
    const s3_mode_t *m = &s_s3r.m;
    if (!dst || !dst->pixels || !vs.memory || m->xres == 0) return;
    s3_draw_overlay(dst, m);
    /* §edge-latch — the cursor block as of this frame's top (86Box
     * hwcursor_latch at vc == vtotal) */
    vga_edge_s3_hwc_t h = { vs.s3.hwc_ena, vs.s3.hwc_xoff, vs.s3.hwc_yoff, 0,
                            vs.s3.hwc_x, vs.s3.hwc_y, vs.s3.hwc_addr,
                            vs.s3.hwc_fg_col, vs.s3.hwc_bg_col };
    (void)vga_raster_edge(VGA_EDGE_S3_HWC, &h, sizeof h);
    vs.s3.hwcl_ena    = h.ena;
    vs.s3.hwcl_x      = h.x;
    vs.s3.hwcl_y      = h.y;
    vs.s3.hwcl_xoff   = h.xoff;
    vs.s3.hwcl_yoff   = h.yoff;
    vs.s3.hwcl_addr   = h.addr;
    vs.s3.hwcl_fg_col = h.fg;
    vs.s3.hwcl_bg_col = h.bg;
    s3_draw_hwcursor(dst, m->xres, m->yres, m->bpp);
}

/* ================================================================== */
/* Cirrus Logic GD5446 SVGA packed/direct render                       */
/* ================================================================== */
/*
 * Unlike DISPI/VBE, a Cirrus SVGA mode is programmed entirely through
 * the standard VGA CRTC plus the Cirrus extended registers — there is no
 * xres/yres/line_offset handshake.  We reconstruct the geometry the same
 * way the Cirrus VGABIOS (clext.c) and QEMU do:
 *
 *   width  = (CRTC 0x01 + 1) × 8          horizontal display end, 8 px/char
 *   height = vertical_display_end + 1      (halved if double-scanned)
 *   pitch  = CRTC 0x13 (+ 0x1b bit4 hi) × 8   offset register, DWORD mode
 *   start  = CRTC 0x0c/0x0d (+ 0x1b/0x1d hi) × 4   display start, DWORD
 *
 * Pixel depth comes from SR07 (bit0 = extended enable, bits[3:1] = format).
 * See third_party/seabios/vgasrc/clext.c
 * (clext_get_linelength / clext_get_displaystart).
 */
BOOLEAN vga_cirrus_geometry(cirrus_geom_t *g)
{
    if (!g) return FALSE;

    UINT8 sr07 = vs.cirrus.sr[0x07];
    if (!(sr07 & 0x01))                    /* extended mode not enabled */
        return FALSE;

    /* Pixel depth (86Box gd54xx_recalctimings): SR07 bit0 selects the packed
     * fetch, but the DEPTH is the RAMDAC's interpretation, gated by hidden-DAC
     * bit7 — without it the scan-out stays 8bpp whatever SR07[3:1] says.
     * Bit6 set opens the extended-mode nibble (0=15bpp, 1=16bpp, 5=24/32 by
     * SR07, 8/9=8bpp, 0xf=by SR07); bit6 clear is plain 15bpp (5-5-5).
     * SeaBIOS clext programs 0xf0 (15) / 0xe1 (16) / 0xe5 (24). */
    UINT8 bpp = 8;
    UINT8 hdr = vs.cirrus.hidden_dac;
    if (hdr & 0x80) {
        if (hdr & 0x40) {
            switch (hdr & 0x0f) {
            case 0x0: bpp = 15; break;
            case 0x1: bpp = 16; break;
            case 0x5: bpp = (cirrus_is_5434() && (sr07 & 0x0e) == 0x08) ? 32 : 24; break;
            case 0x8:
            case 0x9: bpp = 8;  break;
            case 0xf:
                switch (sr07 & 0x0e) {
                case 0x02:
                case 0x06: bpp = 16; break;
                case 0x04: bpp = 24; break;
                case 0x08: bpp = cirrus_chip_id() >= CIRRUS_ID_CLGD5430 ? 32 : 8; break;   /* 86Box: 32 bpp 5430+ */
                default:   bpp = 8;  break;
                }
                break;
            default:  bpp = 8;  break;
            }
        } else {
            bpp = 15;
        }
    }

    /* Horizontal display width = character count (CR01+1) × pixels-per-charclock,
     * and the charclock width is SR01 bit 3 (dot clock divide-by-2): 16 dots when
     * set, 8 when clear.  That is the canon — 86Box `svga_recalctimings`
     * (§dots_per_clock, vid_svga.c) — and it is the same bit the text path
     * already reads as `vs.x_dotclockdiv2`.
     *
     * This used to key off SR07's pixel-format nibble instead ("BPP_16 clocking
     * with 8bpp scan-out ⇒ twice as wide"), a rule that appears nowhere in the
     * canon.  The mode-set axis caught it: streams 1C/1D — the Windows 64K-colour
     * driver at 800x600, SR07=0x07 — came out 1600 wide against the oracle's 800.
     * Across the whole recorded corpus that invented rule fired on exactly those
     * two streams and was wrong on both, while the two streams that legitimately
     * want 16 dots (1E/24, mode 13h's 40 chars × 16 = 640) set SR01 bit 3 and are
     * served by the canon. */
    /* §one reader (vga_regs.c vga_dots_per_clock): 8-or-16 was right for a
     * graphics raster and silently wrong for the states the reference still
     * counts as TEXT — both alpha bits clear with a 9-dot character clock, where
     * it reports 720 and this said 640.  Being a Cirrus does not exempt the card
     * from the character clock. */
    UINT32 w = ((UINT32)vs.CRTC.reg[0x01] + 1) * vga_dots_per_clock();

    /* Vertical display end + 1, i.e. 86Box's `svga->dispend` at the point the
     * card hook runs — before double-scan halving, before interlace doubling. */
    UINT32 dispend = vs.vertical_display_end + 1;

    /* Character-clock width for the 8bpp render, decided BEFORE the doubling
     * below: upstream computes it from (dispend, hdisp) in the first line of
     * gd54xx_recalctimings, and the 512-line doubling happens later in the same
     * function.  `linedbl` there means "lowres", i.e. every source pixel is
     * clocked over two dots. */
    /* §8bpp-double-rate — the correction that has to land BEFORE `hires`.
     *
     * The sequencer is told 16bpp (SR07 pixel format = BPP_16) while the hidden
     * DAC stays OUT of a hicolour mode (bit7 clear, so the palette applies and
     * this is still an 8bpp scan-out).  Each 16-bit fetch is serialised as TWO
     * 8-bit pixels: the card emits two pixels per character clock and the
     * horizontal count is twice the character count.  That is how a GD5446
     * reaches 1152 and 1600 dots, which do not fit 8 dots per clock.
     *
     * Measured on the real ROM (docs/ref/vbios/cirrus-vbios-regdump.log): 1152x864 and
     * 1600x1200 program SR07=0x07 with HDR=0x4a; a genuine 800x600x16 programs
     * SR07=0x07 with HDR=0xc1.  ★The DAC bit is the whole discriminator, and it
     * is what an earlier attempt at this rule was missing: `5ba15e2` keyed on
     * SR07 alone, made 800x600x16 come out 1600 wide, and `ecb4484` removed it
     * as an invention.  The rule was not the invention — the missing gate was.
     *
     * Order matters as much as the rule.  `hires` below is derived from `w`, so
     * with the uncorrected (half) width a 1152x864 desktop reads as a lowres
     * mode and gets pixel-doubled: a quarter of the picture, stretched 2x.  The
     * reference has the same bug for the same reason — its `linedbl` is computed
     * at the top of gd54xx_recalctimings from the uncorrected hdisp, and its own
     * width correction sits in the `else` of that test where it cannot run.
     * Fixed there too (tools/86box-patches/cirrus-8bpp-double-dotrate.patch);
     * 86Box stock renders this mode 576x864, patched 1152x864. */
    if ((sr07 & 0x01) && ((sr07 & 0x0e) == 0x06)
        && !(vs.cirrus.hidden_dac & 0x80))
        w <<= 1;

    UINT8 hires = ((dispend * 9u / 10u) >= w) ? 0u : 1u;

    /* §lowres-source-width — the lowres arm clocks every source pixel over two
     * dots, so it must draw 2*w dots from the w pixels the CRTC counts, not w
     * dots from w/2 of them.  86Box's 8bpp_lowres draws hdisp dots and so reads
     * half the row: Sonic & Knuckles Collection's DirectDraw 320x240 (SR07=a1,
     * CR01=27 → 320, CR13=28 → 320-byte rows, CR09=41 double scan; 10-31) came
     * out as its LEFT HALF stretched 2x, while VRAM held the whole 320x240 frame.
     * The mode's own clock says one pixel per dot: VCLK 3 = 12.6 MHz over a
     * 400-dot line = 31.5 kHz.  QEMU (cirrus_get_resolution: (CR01+1)*8 pixels)
     * and Bochs (svga_cirrus.cc: double-scan and taller than wide → output width
     * x2, every source pixel shown) both show all 320 — two lineages against
     * the one we ported.  86Box carries the same fix (vid_cl54xx.c
     * §lowres-source-width · docs/oracle/UPSTREAM-DEFECTS.md §1.33). */
    /* §lowres-source-width-hicolor — the same holds at 15/16/24 bpp: Pandemonium's
     * DirectDraw 320x240 «Thousands» (SR07=a3 · CR01=27 → 320 · CR13=50 → 640-byte
     * rows = 320 pixels · CR09=41) came out 320 dots wide and 480 tall — stretched
     * vertically only (user, 10-31).  86Box draws it with svga_render_16bpp_lowres,
     * every pixel over two dots; the flat 15/16/24 loops below now read pixel gx>>1. */
    if (!hires)
        w <<= 1;

    /* The one width doubling this card DOES have (86Box gd54xx_recalctimings):
     * a 512-line non-interlaced display on a 5434 or later scans out twice as
     * wide as the character count. */
    if (dispend == 512 && !vga_interlace() && cirrus_is_5434())     /* §one reader (vga_regs.c) */
        w <<= 1;

    /* dispend IS the displayed raster height.  Double-scan does NOT shrink it —
     * it repeats each memory row down the screen, so the picture gets TALLER on
     * the glass while the framebuffer stays the same size.
     *
     * We halved it here, and that was backwards.  86Box never divides dispend:
     * `svga->linedbl = crtc[9] & 0x80` only selects the line-doubling path in
     * the scan loop (vid_svga.c:925, :1525), and the size it publishes is the
     * raster it actually drew (vid_svga.c:2221 `ys_temp = wy + 1`, incremented
     * again when vertical_linedbl).  Our own standard-VGA renderers already do
     * it the right way — vga_render_gfx.c's vga_y_scanrepeat() replicates rows
     * and keeps the full height — so the Cirrus packed path was the one place
     * inverted against both the reference and the rest of our tree.
     *
     * Measured by vgafuzz against the oracle: every double-scanned case reported
     * exactly half the oracle's height (0x00C8 vs 0x0190, 0x00F0 vs 0x01E0,
     * 0x012C vs 0x0258).  The repeat factor is the same one the other renderers
     * use — max scan line + the double-scan bit — so the row a scanline reads
     * is gy/yrep (applied in vga_render_cirrus below). */
    UINT32 h = dispend;
    /* Interlaced modes program the vertical display end for ONE field; the full
     * frame is twice as tall.  The framebuffer itself is progressive (linear
     * rows), so the doubled height reads straight through.  1280x1024 (87Hz-int)
     * and 1600x1200 (96Hz-int) need this — without it they decode at half height
     * and the desktop is clipped vertically.
     *
     * §one reader (vga_regs.c vga_interlace) for the bit.  `dispend` above stays
     * the RAW field height on purpose: the two card rules just above it — the
     * hires character-clock decision and the 512-line width doubling — are both
     * expressed against the field, which is where 86Box evaluates them
     * (gd54xx_recalctimings runs before the scan loop weaves the fields). */
    if (vga_interlace()) h <<= 1;

    /* Byte pitch — the CANONICAL Cirrus encoding, NOT the standard-VGA
     * vs.line_offset (which decodes CRTC 0x13 by the CR14 DWORD / CR17 byte-word
     * bits and gives ×2/×4/×8).  Cirrus packed SVGA is byte-addressed (CR14
     * DWORD=0, CR17 byte-mode=1), so the standard formula yields CRTC[0x13]×2 =
     * a quarter of the true pitch (the "Duke3D VESA horizontal-4x-repeat" bug).
     * The Cirrus offset register is always in 8-byte units with a 9th bit in
     * CR1B[4], matching 86Box gd54xx_recalctimings (rowoffset = crtc[0x13] |
     * ((crtc[0x1b]&0x10)<<4); pitch = rowoffset<<3) and the SeaVGABIOS clext
     * driver's own clext_get_linelength (rowoffset*8). */
    UINT32 pitch = cirrus_rowoffset() << 3;      /* §start-latch — one reader */
    UINT32 raw   = cirrus_start_latch();

    g->base    = raw * 4;
    g->pitch   = pitch;
    g->w       = w;
    g->h       = h;
    g->bpp     = bpp;
    g->highres = hires ? TRUE : FALSE;
    /* Same repeat factor the standard-VGA renderers use (vga_render_gfx.c
     * vga_y_scanrepeat): each memory row spans max-scan-line+1 scanlines,
     * doubled again by CRTC9 bit7.  Computed from the raw register so it is
     * correct after a snapshot load. */
    {
        UINT32 rep = ((UINT32)(vs.CRTC.reg[9] & 0x1F) + 1u)
                   * ((vs.CRTC.reg[9] & 0x80) ? 2u : 1u);
        g->yrep = rep ? rep : 1u;
    }
    return (w != 0 && h != 0 && pitch != 0);
}

/* GD5446 HDR[4] «32K Color Control» (TRM §8.37): in 5:5:5 a pixel with bit 15
 * set is a palette index in bits 7:0 (bits 14:8 ignored) — 5:5:5 over a
 * 256-colour image pixel by pixel.  The stock BIOS uses it for its 32K modes. */
/* (applied in flat_row, fmt 15 with `mix`: pal[] — §pal256, the pel mask is in the table) */

void vga_render_cirrus(surface_t *dst)
{
    if (!dst || !dst->pixels || !vs.memory) return;

    cirrus_geom_t g;
    if (!vga_cirrus_geometry(&g)) return;
    if (g.bpp == 32) return;                /* 32bpp: no driver exercises it yet */
    if (g.w > (UINT32)dst->w || g.h > (UINT32)dst->h) return;

    /* §display-wrap (cirrus_gd54xx.c) — the scan-out counter WRAPS at the display
     * mask; it does not run off the end of memory.  So the fetch is masked and
     * the height needs no clamp: every address is in range by construction, and
     * a start past the mask comes back round exactly as the card does it.
     *
     * The clamp that stood here cut the picture short instead ("clamp height so
     * the last scanline stays inside VRAM"), which is a different picture from
     * the reference's whenever the start is high — and with CR1B bit1 clear that
     * is most of the address space, since the card wraps at 256 KB. */
    UINT32 vmask = cirrus_display_mask();
    if (g.h == 0) return;
    if (g.h > (UINT32)dst->h) g.h = (UINT32)dst->h;

    surface_set_used(dst, g.w, g.h);

    /* §indexed-one-function — 8bpp is not a Cirrus renderer at all upstream, it
     * is svga_render_8bpp_lowres/highres, i.e. the shared indexed scan-out.
     * Going through it is what puts the CRTC address remap (byte/word/dword +
     * the CRTC17 bit0/bit1 row-scan substitutions), the split, the preset row
     * scan and the pel pan on this path; the flat loop below had none of them.
     * See vga_render_packed_svga8(). */
    if (g.bpp == 8) {
        vga_render_packed_svga8(dst, g.w, g.h, g.highres);
        surface_dirty_mark(dst, 0, g.h);
        return;
    }

    const UINT32 xsh = g.highres ? 0u : 1u;   /* §lowres-source-width-hicolor */
    /* 15: GD5446 HDR[4] 32K mix — bit 15 set = palette index (flat_row) */
    const UINT32 mix = (g.bpp == 15) ? (vs.cirrus.hidden_dac & 0x10u) : 0u;
    const UINT32 *pal = mix ? vga_pal256(0u) : NULL;
    if (g.bpp == 15 || g.bpp == 16 || g.bpp == 24)
        for (UINT32 gy = 0; gy < g.h; gy++)
            flat_line(dst->pixels + gy * dst->stride, g.w, g.bpp, xsh, vs.memory,
                      g.base + (gy / g.yrep) * g.pitch, vmask, pal, mix);   /* §flat-fast */

    surface_dirty_mark(dst, 0, g.h);
}

/* ================================================================== */
/* §raster-cirrus-svga — vga_render_cirrus one scanline at a time      */
/* ================================================================== */
/* The same decode as vga_render_cirrus above, split at the frame loop: the
 * geometry at the frame top (vc == 0), the start address as the raster
 * latched it at the retrace (ma_latch — what vga_effective_scroll hands the
 * frame-at-once path on the raster thread), then one row per display line.
 * 8bpp is the shared indexed scan-out (vga_render_packed_svga8 → render_
 * indexed_gfx), so it goes through the indexed line renderer with this arm's
 * width / height / highres; 15/16/24bpp is the flat fetch, copied per line.
 * 32bpp is not drawable here either. */
static struct { UINT32 base, pitch, w, h, yrep, vmask; UINT8 bpp, xsh; } s_csvga;

BOOLEAN vga_cirrus_svga_raster_prepare(surface_t *dst, UINT32 ma_latch, UINT8 pan,
                                       UINT32 *w_out, UINT32 *h_out, BOOLEAN *indexed8)
{
    cirrus_geom_t g;
    if (!dst || !dst->pixels || !vs.memory) return FALSE;
    if (!vga_cirrus_geometry(&g)) return FALSE;
    if (g.bpp == 32) return FALSE;
    if (g.w > (UINT32)dst->w || g.h == 0) return FALSE;
    if (g.h > (UINT32)dst->h) g.h = (UINT32)dst->h;
    surface_set_used(dst, g.w, g.h);
    *w_out = g.w; *h_out = g.h;
    if (g.bpp == 8) {
        vga_indexed_raster_prepare_8bpp(g.w, g.h, ma_latch, g.highres, pan);
        *indexed8 = TRUE;
        return TRUE;
    }
    s_csvga.base = ma_latch * 4u; s_csvga.pitch = g.pitch; s_csvga.w = g.w; s_csvga.h = g.h;
    s_csvga.yrep = g.yrep; s_csvga.vmask = cirrus_display_mask(); s_csvga.bpp = g.bpp;
    s_csvga.xsh = g.highres ? 0u : 1u;       /* §lowres-source-width-hicolor */
    *indexed8 = FALSE;
    return TRUE;
}

/* §retrace-freeze — the VRAM bytes row gy reads: [start, start + bytes), each & mask */
BOOLEAN vga_cirrus_svga_line_span(UINT32 gy, UINT32 *start, UINT32 *bytes, UINT32 *mask)
{
    if (gy >= s_csvga.h || s_csvga.bpp == 8) return FALSE;
    *start = s_csvga.base + (gy / s_csvga.yrep) * s_csvga.pitch;
    *bytes = (s_csvga.w >> s_csvga.xsh) * (s_csvga.bpp == 24 ? 3u : 2u);
    *mask  = s_csvga.vmask;
    return TRUE;
}

void vga_cirrus_svga_raster_line(surface_t *dst, UINT32 gy)
{
    if (gy >= s_csvga.h) return;
    if (s_csvga.bpp != 15 && s_csvga.bpp != 16 && s_csvga.bpp != 24) return;
    UINT32  sbase = s_csvga.base + (gy / s_csvga.yrep) * s_csvga.pitch;
    UINT32 *row   = dst->pixels + (UINTN)gy * dst->stride;
    /* 15: GD5446 HDR[4] 32K mix — bit 15 set = palette index (flat_row) */
    const UINT32 mix = (s_csvga.bpp == 15) ? (vs.cirrus.hidden_dac & 0x10u) : 0u;
    flat_line(row, s_csvga.w, s_csvga.bpp, s_csvga.xsh, VGA_SCAN_MEM(), sbase, s_csvga.vmask,
              mix ? vga_pal256(0u) : NULL, mix);   /* §flat-fast · §retrace-freeze */
}

/* ================================================================== */
/* Comprehensive geometry dump — one-shot diagnostic                   */
/* ================================================================== */
/*
 * Dump the ENTIRE VGA/VBE geometry decode chain to the in-RAM serial log
 * (exported to /HOSTLOG.TXT).  Called from the console `shot` command while
 * the guest is paused (VRAM + registers frozen), so the numbers are coherent
 * with the /CSHOTnnn.PPM captured in the same command.  Purpose: a single
 * bare-metal run captures every value that feeds guest_surface, so a diff
 * against a known-good run (new-drm) pinpoints the divergent layer with no
 * per-value reboot cycle.  Groups A(path) B(raw regs) C(derived) D(surface)
 * E(fb core); postfx (F) + DRM-specific (dumb pitch) are logged separately by
 * the caller.  serial_printf reads every numeric arg 64-bit, no length
 * modifiers, so all ints are cast to UINT64.
 */
void vga_geom_dump(const char *when)
{
    UINT8 sr07 = vs.cirrus.sr[0x07];

    serial_printf("[geom] ======== %s ========\n", when ? when : "");

    /* [A] render-path selection.
     *
     * engine_mapped is §layout-SSOT (cirrus_gd54xx.c): which VRAM representation
     * the A0000 datapath is CURRENTLY wired to, as opposed to which one the
     * registers imply.  It decides the renderer (vga_device.c dispatches every
     * Cirrus mode on it), so leaving it out of the state dump left the one field
     * that can differ while every register agrees — two dumps taken either side
     * of svgaback's SVGA visit were identical in all 14 lines. */
    serial_printf("[geom] A vga_en=%u gfx_alpha=%u vbe_en=%u cir_active=%u "
                  "sr07_ext=%u chain4=%u shift_reg=%u last_bpp=%u engine_mapped=%u\n",
                  (UINT64)vs.vga_enabled, (UINT64)vs.graphics_ctrl.graphics_alpha,
                  (UINT64)vs.vbe.enabled, (UINT64)vs.cirrus.active,
                  (UINT64)(sr07 & 0x01), (UINT64)vs.sequencer.chain_four,
                  (UINT64)vs.graphics_ctrl.shift_reg, (UINT64)vs.last_bpp,
                  (UINT64)cirrus_engine_mapped());

    /* [B] raw registers — the geometry inputs */
    serial_printf("[geom] B CRTC 01=%02x 09=%02x 12=%02x 13=%02x 14=%02x 17=%02x "
                  "0c=%02x 0d=%02x 18=%02x 1b=%02x 1d=%02x\n",
                  (UINT64)vs.CRTC.reg[0x01], (UINT64)vs.CRTC.reg[0x09],
                  (UINT64)vs.CRTC.reg[0x12], (UINT64)vs.CRTC.reg[0x13],
                  (UINT64)vs.CRTC.reg[0x14], (UINT64)vs.CRTC.reg[0x17],
                  (UINT64)vs.CRTC.reg[0x0c], (UINT64)vs.CRTC.reg[0x0d],
                  (UINT64)vs.CRTC.reg[0x18], (UINT64)vs.CRTC.reg[0x1b],
                  (UINT64)vs.CRTC.reg[0x1d]);
    serial_printf("[geom] B SR 04=%02x 06=%02x 07=%02x | GR 09=%02x 0a=%02x 0b=%02x "
                  "mem_map=%u | hidden_dac=%02x pel_mask=%02x memsize=%x\n",
                  (UINT64)vs.cirrus.sr[0x04], (UINT64)vs.cirrus.sr[0x06], (UINT64)sr07,
                  (UINT64)vs.cirrus.gr[0x09], (UINT64)vs.cirrus.gr[0x0a],
                  (UINT64)vs.cirrus.gr[0x0b], (UINT64)vs.graphics_ctrl.memory_mapping,
                  (UINT64)vs.cirrus.hidden_dac, (UINT64)vs.pel.mask,
                  (UINT64)vs.memsize);

    /* The attribute controller, decoded.  It was absent from this dump while
     * being the last input every renderer consults, and that absence is what
     * made the 2026-07-29 Duke3D speckle a three-hypothesis hunt: AR10 bit3
     * (blink) substitutes index bits 3/7 and AR13 (pan) shifts a nibble, so a
     * mode set that leaves either standing from TEXT produces exactly the
     * "flat surfaces fine, textures speckled" picture — with every register in
     * the B rows above still reading correct.  86Box's geomdump gained the
     * same two fields in the oracle patch (tools/86box-patches); this is the
     * matching half, so the two dumps can be diffed line for line. */
    serial_printf("[geom] B AR10=%02x (gfx=%u blink=%u pelpan_compat=%u pelclk=%u "
                  "palsize=%u) AR13=%02x AR11=%02x AR12=%02x vid_en=%u\n",
                  (UINT64)(vs.attribute_ctrl.mode_ctrl.graphics_alpha
                           | (vs.attribute_ctrl.mode_ctrl.display_type << 1)
                           | (vs.attribute_ctrl.mode_ctrl.enable_line_graphics << 2)
                           | (vs.attribute_ctrl.mode_ctrl.blink_intensity << 3)
                           | (vs.attribute_ctrl.mode_ctrl.pixel_panning_compat << 5)
                           | (vs.attribute_ctrl.mode_ctrl.pixel_clock_select << 6)
                           | (vs.attribute_ctrl.mode_ctrl.internal_palette_size << 7)),
                  (UINT64)vs.attribute_ctrl.mode_ctrl.graphics_alpha,
                  (UINT64)vs.attribute_ctrl.mode_ctrl.blink_intensity,
                  (UINT64)vs.attribute_ctrl.mode_ctrl.pixel_panning_compat,
                  (UINT64)vs.attribute_ctrl.mode_ctrl.pixel_clock_select,
                  (UINT64)vs.attribute_ctrl.mode_ctrl.internal_palette_size,
                  (UINT64)vs.attribute_ctrl.horiz_pel_panning,
                  (UINT64)vs.attribute_ctrl.overscan_color,
                  (UINT64)vs.attribute_ctrl.color_plane_enable,
                  (UINT64)vs.attribute_ctrl.video_enabled);

    /* [C] derived geometry — the smoking-gun candidates */
    serial_printf("[geom] C line_offset=%u line_compare=%u vdisp_end=%u ydouble=%u "
                  "xdiv2=%u dac_shift=%u bank_base0=%x bank_base1=%x\n",
                  (UINT64)vs.line_offset, (UINT64)vs.line_compare,
                  (UINT64)vs.vertical_display_end, (UINT64)vs.y_doublescan,
                  (UINT64)vs.x_dotclockdiv2, (UINT64)vs.dac_shift,
                  (UINT64)vs.cirrus.bank_base[0],
                  (UINT64)vs.cirrus.bank_base[1]);

    /* [C] S3 extended-CRTC decode inputs + result */
    {
        s3_mode_t sm = {0};
        BOOLEAN ok = s3_decode_mode(&sm);
        serial_printf("[geom] C S3 act=%u SR01=%02x CR31=%02x CR3A=%02x CR42=%02x "
                      "ADVFUNC=%02x CR50=%02x CR51=%02x CR5D=%02x CR5E=%02x CR67=%02x -> %s x=%u y=%u "
                      "stride=%u start=%x bpp=%u yrep=%u xsh=%u\n",
                      (UINT64)vs.s3.active, (UINT64)vs.sequencer.reg1,
                      (UINT64)vs.s3.crtc[0x31], (UINT64)vs.s3.crtc[0x3a],
                      (UINT64)vs.s3.crtc[0x42], (UINT64)vs.s3.accel.advfunc_cntl,
                      (UINT64)vs.s3.crtc[0x50],
                      (UINT64)vs.s3.crtc[0x51],
                      (UINT64)vs.s3.crtc[0x5d], (UINT64)vs.s3.crtc[0x5e],
                      (UINT64)vs.s3.crtc[0x67], ok ? "OK" : "reject",
                      (UINT64)sm.xres, (UINT64)sm.yres, (UINT64)sm.stride,
                      (UINT64)sm.start, (UINT64)sm.bpp, (UINT64)sm.yrep, (UINT64)sm.xsh);
    }

    /* [C] the drawing engine's own latch.  §accdbg used to hang off
     * vga_renddbg_dump(), which is filled by render_indexed_gfx — so it printed
     * for 8bpp (the path that goes through the shared indexed renderer) and was
     * SILENT for 15/16/32bpp, which take the flat walk below.  Measured
     * 2026-07-31 while chasing a 32bpp blit: the accelerator diagnostics were
     * blind in exactly the mode under investigation.
     *
     * The engine is a separate unit from the renderer, so its state does not
     * belong to one renderer's latch.  It goes here, where the geometry dump
     * already runs unconditionally on every console `shot`. */
    if (vga_card_is_s3())
        s3_accel_dbg_dump();

    cirrus_geom_t g;
    BOOLEAN cg = vga_cirrus_geometry(&g);
    if (cg) {
        UINT32 maxrows = (g.pitch && g.base < vs.memsize)
                       ? (vs.memsize - g.base) / g.pitch : 0;
        serial_printf("[geom] C cirrus_geom OK base=%x pitch=%u w=%u h=%u bpp=%u "
                      "maxrows=%u\n",
                      (UINT64)g.base, (UINT64)g.pitch, (UINT64)g.w, (UINT64)g.h,
                      (UINT64)g.bpp, (UINT64)maxrows);
    } else {
        serial_printf("[geom] C cirrus_geom = (inactive/degenerate)\n");
    }
    serial_printf("[geom] C VBE xres=%u yres=%u bpp=%u vstart=%x vxres=%u vyres=%u "
                  "lfb=%u base=%x dac8=%u\n",
                  (UINT64)vs.vbe.xres, (UINT64)vs.vbe.yres, (UINT64)vs.vbe.bpp,
                  (UINT64)vs.vbe.virtual_start, (UINT64)vs.vbe.virtual_xres,
                  (UINT64)vs.vbe.virtual_yres, (UINT64)vs.vbe.lfb_enabled,
                  (UINT64)vs.vbe.base_address, (UINT64)vs.vbe.dac_8bit);

    /* [D] guest_surface — the capture target */
    surface_t *s = &guest_surface;
    serial_printf("[geom] D guest_surface w=%u h=%u stride=%u used(x=%u y=%u w=%u h=%u) "
                  "pixels=%u\n",
                  (UINT64)s->w, (UINT64)s->h, (UINT64)s->stride,
                  (UINT64)s->used.x, (UINT64)s->used.y, (UINT64)s->used.w,
                  (UINT64)s->used.h, (UINT64)(s->pixels != 0));

    /* [E core] fb — backend-neutral host framebuffer geometry */
    serial_printf("[geom] E fb %ux%u draw_stride=%u ppl=%u swap_rb=%u init=%u\n",
                  (UINT64)fb.width, (UINT64)fb.height, (UINT64)fb.draw_stride,
                  (UINT64)fb.pixels_per_line, (UINT64)fb.swap_rb,
                  (UINT64)fb.initialized);

    /* [P] Standard-VGA planar path (Mode X / unchained — e.g. Second Reality,
     * which uses NO VBE).  These decode the planar addressing that the graphics
     * renderer walks; a wrong plane_offset/chain state garbles it. */
    serial_printf("[geom] P planar: chain4=%u odd_even=%u shift_reg=%u mem_map=%u "
                  "map_mask=%02x plane_offset=%x read_map=%u "
                  "write_mode=%u start=%x\n",
                  (UINT64)vs.sequencer.chain_four, (UINT64)vs.graphics_ctrl.odd_even,
                  (UINT64)vs.graphics_ctrl.shift_reg, (UINT64)vs.graphics_ctrl.memory_mapping,
                  (UINT64)vs.sequencer.map_mask, (UINT64)vs.plane_offset, (UINT64)vs.graphics_ctrl.read_map_select,
                  (UINT64)vs.graphics_ctrl.write_mode,
                  (UINT64)(((UINT32)vs.CRTC.reg[0x0c] << 8) | vs.CRTC.reg[0x0d]));

    /* [G] Cirrus bank-switch total (full per-switch record is the [GEOM] trace) */
    serial_printf("[geom] G bank_switches=%u\n", (UINT64)g_cirrus_bank_switches);

    /* [M] Who actually serves 0xA0000.  Both the legacy VGA planar path and the
     * Cirrus interleaved engine can hold a registration over that address, and
     * mmio_dispatch takes the FIRST matching slot — so the winner is decided by
     * registration ORDER, which no register reports.  When the loser is the one
     * whose renderer runs, the guest's bytes are stored in one layout and scanned
     * out in the other (§layout-SSOT), and every other line of this dump agrees.
     * owner == cirrus_slot is the engine; owner == vga_slot is the legacy path. */
    serial_printf("[geom] M A0000 owner_slot=%d vga_slot=%d cirrus_slot=%d "
                  "engine_mapped=%u (owner!=cirrus while engine_mapped => split)\n",
                  (INT64)mmio_region_index(0xA0000),
                  (INT64)vga_mem_mmio_slot(), (INT64)cirrus_mmio_slot(),
                  (UINT64)cirrus_engine_mapped());

    /* [W] ACTUAL 0xA0000 legacy-window -> VRAM offset via guest_pages[] — where
     * guest window writes REALLY land, independent of the register-derived
     * bank_base[].  Hypothesis: leaving Cirrus packed mode (SR07 bit0 cleared)
     * makes cirrus_update_bank early-return WITHOUT restoring the window to bank 0,
     * so the drag's stale bank persists into SR's mode 13h and displaces its
     * writes.  page0 should be 0 on a clean run; 0x10000 = stale bank 1 (the SR
     * black-scene +64KB displacement). */
    if (guest_pages && vs.memory) {
        UINT64 vbase = (UINT64)(UINTN)vs.memory;
        UINT8 *h0 = guest_pages[0xA0000u >> 12];
        UINT8 *h8 = guest_pages[0xA8000u >> 12];
        serial_printf("[geom] W A0000_win->VRAM: page0=%lx page8=%lx "
                      "(0=clean, 10000=stale bank1)\n",
                      (UINT64)(h0 ? (UINT64)(UINTN)h0 - vbase : ~0ULL),
                      (UINT64)(h8 ? (UINT64)(UINTN)h8 - vbase : ~0ULL));
    }

    /* [V] VRAM content scan — where does non-black content actually live?
     * For the active geometry, sample each frame-page and report non-zero
     * density.  A black frame at the (verified-correct) display base then tells
     * us whether content sits at a DIFFERENT page (writes landed elsewhere — a
     * bank/remap issue) or nowhere (not drawn yet — a mid-clear capture).  512
     * samples/page keeps it cheap; the guest is paused so VRAM is frozen. */
    if (cg && g.pitch && g.h && vs.memory && vs.memsize) {
        UINT32 frame = g.h * g.pitch;
        if (frame && frame <= vs.memsize) {
            serial_printf("[geom] V frame_bytes=%x base_page=%u memsize=%x "
                          "(page: nonzero-samples/512)\n",
                          (UINT64)frame, (UINT64)(g.base / frame),
                          (UINT64)vs.memsize);
            for (UINT32 pg = 0; pg < 16 && (UINT64)pg * frame < vs.memsize; pg++) {
                UINT32 off = pg * frame;
                UINT32 lim = (off + frame <= vs.memsize) ? frame : (vs.memsize - off);
                UINT32 step = lim / 512; if (!step) step = 1;
                UINT32 nz = 0;
                for (UINT32 i = 0; i < lim; i += step)
                    if (vs.memory[off + i]) nz++;
                serial_printf("[geom] V   page%u @%x nz=%u%s\n",
                              (UINT64)pg, (UINT64)off, (UINT64)nz,
                              (off == g.base) ? "  <== DISPLAY BASE" : "");
            }
        }
    }
}

/* ================================================================== */
/* §mac-ptr — where the guest's pointer is, from the card's hardware cursor (DESIGN-MACRO.md §11.25) */
/* ================================================================== */
/* The registers hold the image's top left corner; the pointer itself is the shape's hot spot, which no card is told (VMware's and
 * virtio's are).  It is read off the shape: the corner pixel is drawn = an arrow, its tip · the same upside down = I-beam,
 * hourglass, sizing arrows, cross: the middle · else a hand: the middle of the topmost row.  (An I-beam taken by its corner sent
 * a macro ~10 px beside the text field — and out of a low one, where the arrow comes back, and in again.) */
static BOOLEAN ptr_hot(const UINT64 *r, INT32 *hx, INT32 *hy)      /* FALSE: nothing is drawn */
{
    int t = -1, b = -1; UINT64 all = 0;
    for (int i = 0; i < 64; i++) if (r[i]) { if (t < 0) t = i; b = i; all |= r[i]; }
    *hx = *hy = 0;
    if (t < 0) return FALSE;
    if ((r[0] >> 63) || ((r[0] | r[1]) >> 62)) return TRUE;
    int on = 0, off = 0;
    for (int i = t; i <= b; i++) { on += __builtin_popcountll(r[i]); off += __builtin_popcountll(r[i] ^ r[t + b - i]); }
    const BOOLEAN mid = off * 5 <= on;
    const UINT64 span = mid ? all : r[t];
    *hx = (__builtin_clzll(span) + 63 - __builtin_ctzll(span)) / 2;
    *hy = mid ? (t + b) / 2 : t;
    return TRUE;
}

/* Where the pointer is, as the driver last wrote it (not as the last frame drew it).  FALSE = no hardware cursor is on — text,
 * DOS programs, and a driver that draws the pointer into the picture. */
BOOLEAN vga_pointer(INT32 *x, INT32 *y)
{
    UINT64 r[64] = { 0 };                    /* the shape: bit 63 = the left column, 1 = drawn */
    INT32 hx, hy;
    const UINT32 mask = vs.memsize - 1u;
    if (virtio_gpu_scanout_on()) return virtio_gpu_pointer(x, y);
    if (vmsvga_on()) return vmsvga_pointer(x, y);
    if (!vs.memory || !vs.memsize) return FALSE;
    if (vga_card_is_banshee()) {
        if (!banshee_desktop_on()) return FALSE;
        banshee_desktop_t d;
        banshee_desktop(&d);
        if (!(d.vidproc & BANSHEE_HWCURSOR_ENA)) return FALSE;
        *x = (INT32)(d.cur_loc & 0x7ffu) - 64; *y = (INT32)((d.cur_loc >> 16) & 0x7ffu) - 64;
        const BOOLEAN x11 = (d.vidproc & BANSHEE_CURSOR_X11) != 0;
        for (UINT32 i = 0; i < 64u; i++)
            for (UINT32 k = 0; k < 8u; k++) {
                const UINT8 p0 = vs.memory[((d.cur_pat & 0xfffff0u) + i * 16u + k) & mask], p1 = vs.memory[((d.cur_pat & 0xfffff0u) + i * 16u + 8u + k) & mask];
                r[i] = r[i] << 8 | (UINT8)(x11 ? p0 : (UINT8)~p0 | p1);
            }
    } else if (vs.s3.active) {               /* off the left or top edge: 0 and the part of the pattern skipped */
        if (!vs.s3.hwc_ena || vs.s3.hwc_xoff >= 63 || vs.s3.hwc_yoff >= 63) return FALSE;
        *x = (INT32)vs.s3.hwc_x - vs.s3.hwc_xoff; *y = (INT32)vs.s3.hwc_y - vs.s3.hwc_yoff;
        const BOOLEAN x11 = (vs.s3.crtc[0x55] & 0x10) != 0;
        const UINT32 a0 = vs.s3.hwc_addr - vs.s3.hwc_yoff * 16u;
        for (UINT32 i = 0; i < 64u; i++)
            for (UINT32 k = 0; k < 8u; k++) {
                const UINT32 a = a0 + i * 16u + (k & ~1u) * 2u + (k & 1u);
                const UINT8 p0 = hwc_byte(a, 8), p1 = hwc_byte(a + 2u, 8);
                r[i] = r[i] << 8 | (UINT8)(x11 ? p0 : (UINT8)~p0 | p1);
            }
    } else if (vs.cirrus.active && vs.cirrus.hwc_ena) {
        *x = (INT32)(INT16)vs.cirrus.hwc_x; *y = (INT32)(INT16)vs.cirrus.hwc_y;
        const UINT32 n = vs.cirrus.hwc_xsize == 64 ? 64u : 32u, a0 = cirrus_hwc_addr();
        const UINT32 p1 = n == 64u ? 8u : 0x80u, pitch = n == 64u ? 16u : 4u;
        for (UINT32 i = 0; i < n; i++)
            for (UINT32 k = 0; k < n / 8u; k++)
                r[i] |= (UINT64)(UINT8)(vs.memory[(a0 + i * pitch + k) & mask] | vs.memory[(a0 + i * pitch + k + p1) & mask]) << (56u - 8u * k);
    } else return FALSE;
    if (!ptr_hot(r, &hx, &hy)) return FALSE;     /* an empty shape: a game hid the pointer and draws its own — the place is where it was left */
    *x += hx; *y += hy;
    return TRUE;
}
