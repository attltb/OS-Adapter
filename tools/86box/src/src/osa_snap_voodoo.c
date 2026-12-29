/*
 * osa_snap_voodoo — 3dfx Voodoo 1/2 카드 상태 («OS Adapter 페이로드 레이아웃»)
 *
 * 정본 = OS-Adapter/src/guest/vga/voodoo/voodoo_host.c voodoo_host_snap_save:
 *   u32 hdr[6] = { 'VDOO', sizeof(voodoo_t), 카드 수, 표시 폭, 표시 높이, 0 }
 *   카드마다: voodoo_t 이미지 (우리 빌드 배치 · 호스트 몫은 비움) · fb_mem 4 MB · tex_mem[0] · (dual 이면) tex_mem[1]
 *
 * ★두 축의 voodoo_t 는 같은 소스지만 호스트 타입(pc_timer_t · mem_mapping_t) 크기가 달라 그 뒤
 *   필드가 밀린다 — 그래서 통째 memcpy 가 아니라 이름별로 옮긴다.  우리 쪽 배치표 =
 *   osa_voodoo_layout.h (tools/gen-voodoo-layout.py 가 만든다).  표의 sizeof 가 파일 머리와
 *   다르면 낡은 표다 — 엉뚱한 바이트를 옮기지 않고 거절한다.
 *
 * 로드만 있다 (2026-11-08 — 우리 스냅샷을 86Box 에 올려 대조하려고).  86Box 가 저장하는 쪽은
 * 아직 이 모듈을 안 쓴다 — 저장본에 'VDOO' 가 없으면 우리 로더는 Voodoo 를 지금 상태로 둔다.
 *
 * 옮기지 않는 것 = 이 프로세스의 것 (우리 로더가 «keep» 하는 목록과 같다): 사상 · 메모리 포인터 ·
 * 스레드·이벤트·뮤텍스 · 큐 · 텍스처 캐시 · 재컴파일러 · 타이머 구조체.  타이머는 «남은 시간» 으로
 * 다시 건다 (우리 이미지의 timer.due = 저장 순간부터 남은 µs<<32).
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdint.h>
#include <inttypes.h>
#include <string.h>
#include <stdlib.h>
#include <stddef.h>
#include <wchar.h>
#include <math.h>
#define HAVE_STDARG_H
#include <86box/86box.h>
#include "cpu.h"
#include <86box/machine.h>
#include <86box/device.h>
#include <86box/mem.h>
#include <86box/pci.h>
#include <86box/rom.h>
#include <86box/timer.h>
#include <86box/plat.h>
#include <86box/thread.h>
#include <86box/video.h>
#include <86box/vid_svga.h>
#include <86box/vid_voodoo_common.h>
#include <86box/vid_voodoo_fifo.h>
#include <86box/vid_voodoo_render.h>
#include <86box/osa_snap.h>

#define OSA_VDOO_MAGIC 0x4F4F4456u   /* 'VDOO' — 우리 voodoo.c k_snap.magic */
#define FB_MEM_BYTES   (4u * 1024u * 1024u)

/* ---- 카드 등록 (vid_voodoo.c voodoo_init 이 부른다) ---- */
static void     *g_set;
static voodoo_t *g_cards[2];
static int       g_ncards;

void
osa_voodoo_note(void *set, voodoo_t *a, voodoo_t *b)
{
    g_set      = set;
    g_cards[0] = a;
    g_cards[1] = b;
    g_ncards   = b ? 2 : 1;
}
extern void osa_voodoo_recalcmapping(void *set);

/* ---- 배치표 ---- */
typedef struct {
    const char *name;
    uint32_t    ours_off, ours_size, box_off, box_size;
} vl_t;
static const vl_t vl[] = {
#define OSA_VL(n, off, sz) { #n, (off), (sz), (uint32_t) offsetof(voodoo_t, n), (uint32_t) sizeof(((voodoo_t *) 0)->n) },
#define OSA_VL_OURS(n, off, sz)   /* 우리 스냅샷 전용 — 86Box 에 없다 */
#include "osa_voodoo_layout.h"
#undef OSA_VL_OURS
#undef OSA_VL
};
/* 이 프로세스의 것 — 라이브 값을 둔다. */
static const char *const vl_keep[] = {
    "mapping", "fb_mem", "tex_mem", "tex_mem_w", "swap_mutex", "svga", "fifo_thread", "render_thread",
    "wake_fifo_thread", "wake_main_thread", "fifo_not_full_event", "fifo_empty_event", "render_not_full_event",
    "wake_render_thread", "fifo", "params_buffer", "texture_cache", "force_blit_mutex", "codegen_data",
    "jit_last_block", "jit_generation", "set", "vram", "changedvram", "priv", "render_thread_run",
    "render_threads", "odd_even_mask", "timer", "wake_timer", "time", "render_time", NULL
};
static int
vl_kept(const char *n)
{
    for (int i = 0; vl_keep[i]; i++)
        if (!strcmp(vl_keep[i], n))
            return 1;
    return !strncmp(n, "osa_", 4);   /* 우리 쪽 스냅샷용 필드 — 86Box 에 없다 */
}
static const vl_t *
vl_find(const char *n)
{
    for (size_t i = 0; i < sizeof vl / sizeof vl[0]; i++)
        if (!strcmp(vl[i].name, n))
            return &vl[i];
    return NULL;
}
static uint32_t
img_u32(const uint8_t *img, const char *n)
{
    const vl_t *e = vl_find(n);
    uint32_t    v = 0;
    if (e)
        memcpy(&v, img + e->ours_off, e->ours_size < 4 ? e->ours_size : 4);
    return v;
}
/* 우리 shim 의 pc_timer_t = { cb, priv, due, enabled } (osa_voodoo_shim.h) */
static void
img_timer(const uint8_t *img, const char *n, uint64_t *due, int *enabled)
{
    const vl_t *e = vl_find(n);
    *due = 0;
    *enabled = 0;
    if (!e || e->ours_size < 28)
        return;
    memcpy(due, img + e->ours_off + 16, 8);
    memcpy(enabled, img + e->ours_off + 24, 4);
}

static int
rd(FILE *f, void *p, uint32_t n, uint32_t *left)
{
    if (*left < n || fread(p, 1, n, f) != n)
        return -1;
    *left -= n;
    return 0;
}

static void
fifo_thread_stop(voodoo_t *v)
{
    v->flush           = 1;
    v->cmdfifo_enabled = 0;
    v->fifo_thread_run = 0;
    thread_set_event(v->wake_fifo_thread);
    thread_wait(v->fifo_thread);
    v->fifo_thread = NULL;
    voodoo_wait_for_render_thread_idle(v);
}

static int
vdoo_load_stream(FILE *f, uint32_t size)
{
    uint32_t left = size, hdr[6];
    uint8_t *img;
    int      bad = 0;

    if (rd(f, hdr, sizeof hdr, &left) || hdr[0] != OSA_VDOO_MAGIC) {
        pclog("[osa_snap] ★ voodoo: 머리가 'VDOO' 가 아니다\n");
        return -1;
    }
    if (hdr[1] != OSA_VOODOO_OURS_SIZEOF) {
        pclog("[osa_snap] ★ voodoo: 카드 이미지 %u B ≠ 배치표 %u B — 표가 낡았다 "
              "(tools/gen-voodoo-layout.py) · Voodoo 는 지금 상태로 둔다\n", hdr[1], OSA_VOODOO_OURS_SIZEOF);
        fseek(f, left, SEEK_CUR);
        return 0;
    }
    if ((int) hdr[2] != g_ncards) {
        pclog("[osa_snap] ★ voodoo: 저장 카드 %u 장 ≠ 지금 %d 장 — 같은 Voodoo 설정으로 띄워라 · 건너뜀\n",
              hdr[2], g_ncards);
        fseek(f, left, SEEK_CUR);
        return 0;
    }
    if (!(img = malloc(OSA_VOODOO_OURS_SIZEOF)))
        return -1;

    for (int i = 0; i < g_ncards; i++)
        fifo_thread_stop(g_cards[i]);

    for (int i = 0; i < g_ncards && !bad; i++) {
        voodoo_t *v = g_cards[i];
        uint32_t  tex;
        uint64_t  due;
        int       en;

        if (rd(f, img, OSA_VOODOO_OURS_SIZEOF, &left)) {
            bad = -1;
            break;
        }
        if ((int) img_u32(img, "dual_tmus") != v->dual_tmus || (int) img_u32(img, "texture_size") != v->texture_size
            || (int) img_u32(img, "type") != v->type) {
            pclog("[osa_snap] ★ voodoo: 카드 모델이 다르다 (type %u/%d · tmus %u/%d · tex %u/%d MB) — 같은 Voodoo 로 띄워라\n",
                  img_u32(img, "type"), v->type, img_u32(img, "dual_tmus"), v->dual_tmus,
                  img_u32(img, "texture_size"), v->texture_size);
            bad = -1;
            break;
        }
        tex = (uint32_t) v->texture_size << 20;
        if (rd(f, v->fb_mem, FB_MEM_BYTES, &left) || rd(f, v->tex_mem[0], tex, &left)
            || (v->dual_tmus && rd(f, v->tex_mem[1], tex, &left))) {
            bad = -1;
            break;
        }

        for (size_t k = 0; k < sizeof vl / sizeof vl[0]; k++) {
            const vl_t *e = &vl[k];
            if (vl_kept(e->name))
                continue;
            if (e->ours_size != e->box_size) {
                pclog("[osa_snap] ★ voodoo: 필드 %s 크기 %u/%u — 건너뜀\n", e->name, e->ours_size, e->box_size);
                continue;
            }
            memcpy((uint8_t *) v + e->box_off, img + e->ours_off, e->box_size);
        }

        /* 큐는 비어 있다 — 그렇게 둔다 (우리 로더와 같다). */
        v->fifo_read_idx = v->fifo_write_idx;
        for (int t = 0; t < 4; t++) {
            PARAMS_READ_IDX(v, t)    = PARAMS_WRITE_IDX(v);
            RENDER_VOODOO_BUSY(v, t) = 0;
        }
        for (int m = 0; m < 2; m++)
            for (int k = 0; k < TEX_CACHE_MAX; k++) {
                texture_t *t = &v->texture_cache[m][k];
                t->base      = (uint32_t) -1;
                t->refcount  = 0;
                memset((void *) t->refcount_r, 0, sizeof t->refcount_r);
            }
        img_timer(img, "timer", &due, &en);
        if (en)
            timer_set_delay_u64(&v->timer, (uint64_t) ((double) due / 4294967296.0 * (double) TIMER_USEC));
        img_timer(img, "wake_timer", &due, &en);
        if (en)
            timer_set_delay_u64(&v->wake_timer, (uint64_t) ((double) due / 4294967296.0 * (double) TIMER_USEC));
        else
            timer_disable(&v->wake_timer);
        memset(v->dirty_line, 1, sizeof v->dirty_line);
        thread_set_event(v->fifo_empty_event);
        thread_set_event(v->fifo_not_full_event);
        v->fifo_empty_signaled = 1;
        v->voodoo_busy         = 0;
    }
    free(img);

    for (int i = 0; i < g_ncards; i++) {
        voodoo_t *v        = g_cards[i];
        v->fifo_thread_run = 1;
        v->flush           = 0;
        v->fifo_thread     = thread_create(voodoo_fifo_thread, v);
        thread_set_event(v->wake_fifo_thread);
    }
    if (bad)
        return -1;
    osa_voodoo_recalcmapping(g_set);
    {
        int on = g_cards[0]->fbiInit0 & 1;
        if (g_ncards == 2)
            on |= g_cards[1]->fbiInit0 & 1;
        if (g_cards[0]->svga)
            svga_set_override(g_cards[0]->svga, on);
    }
    if (left)
        fseek(f, left, SEEK_CUR);
    pclog("[osa_snap] voodoo: 카드 %d 장 복원 (필드 %zu 개 이름별 · 출력 %s)\n", g_ncards, sizeof vl / sizeof vl[0],
          (g_cards[0]->fbiInit0 & 1) ? "Voodoo" : "VGA 통과");
    return 0;
}

/* ---- 저장: 86Box 카드 → 우리 배치의 이미지 (우리 로더가 그대로 읽는다) ---- */
static void
card_to_rest(voodoo_t *voodoo)   /* FIFO_EMPTY 가 이 이름을 쓴다 */
{
    voodoo->flush = 1;
    for (;;) {
        const int cmd_idle = !voodoo->cmdfifo_enabled
                             || (voodoo->cmdfifo_depth_rd == voodoo->cmdfifo_depth_wr && !voodoo->cmdfifo_in_sub);
        if (FIFO_EMPTY && cmd_idle && !voodoo->voodoo_busy)
            break;
        thread_set_event(voodoo->wake_fifo_thread);
        plat_delay_ms(1);
    }
    voodoo_wait_for_render_thread_idle(voodoo);
    voodoo->flush = 0;
}
static void
put_timer(uint8_t *img, const char *n, pc_timer_t *t)
{
    const vl_t *e = vl_find(n);
    uint64_t    due;
    int         en = (t->flags & TIMER_ENABLED) ? 1 : 0;
    if (!e || e->ours_size < 28)
        return;
    due = en ? (uint64_t) ((double) timer_get_remaining_u64(t) / (double) TIMER_USEC * 4294967296.0) : 0;
    memset(img + e->ours_off, 0, e->ours_size);
    memcpy(img + e->ours_off + 16, &due, 8);
    memcpy(img + e->ours_off + 24, &en, 4);
}
static int
vdoo_save_stream(FILE *f)
{
    uint32_t hdr[6] = { OSA_VDOO_MAGIC, OSA_VOODOO_OURS_SIZEOF, (uint32_t) g_ncards,
                        (uint32_t) g_cards[0]->h_disp, (uint32_t) g_cards[0]->v_disp, 0 };
    uint8_t *img = calloc(1, OSA_VOODOO_OURS_SIZEOF);
    int      bad = !img || fwrite(hdr, sizeof hdr, 1, f) != 1;

    for (int i = 0; i < g_ncards && !bad; i++)
        card_to_rest(g_cards[i]);
    for (int i = 0; i < g_ncards && !bad; i++) {
        voodoo_t *v   = g_cards[i];
        uint32_t  tex = (uint32_t) v->texture_size << 20;
        memset(img, 0, OSA_VOODOO_OURS_SIZEOF);
        for (size_t k = 0; k < sizeof vl / sizeof vl[0]; k++) {
            const vl_t *e = &vl[k];
            if (vl_kept(e->name) || e->ours_size != e->box_size)
                continue;
            memcpy(img + e->ours_off, (const uint8_t *) v + e->box_off, e->box_size);
        }
        /* 비운 자리 — 우리 저장과 같다 (큐는 비었고 텍스처 캐시는 다시 만든다) */
        { const vl_t *e = vl_find("texture_present"); if (e) memset(img + e->ours_off, 0, e->ours_size); }
        { const vl_t *e = vl_find("voodoo_busy");     if (e) memset(img + e->ours_off, 0, e->ours_size); }
        put_timer(img, "timer", &v->timer);
        put_timer(img, "wake_timer", &v->wake_timer);
        bad = fwrite(img, OSA_VOODOO_OURS_SIZEOF, 1, f) != 1 || fwrite(v->fb_mem, FB_MEM_BYTES, 1, f) != 1
              || fwrite(v->tex_mem[0], tex, 1, f) != 1 || (v->dual_tmus && fwrite(v->tex_mem[1], tex, 1, f) != 1);
    }
    free(img);
    return bad ? -1 : 0;
}

static uint32_t
vdoo_fingerprint(void)   /* 우리 voodoo.c snap_fingerprint 와 같은 꼴: model<<24 | sli<<20 | fb_mb<<8 | tex_mb */
{
    const voodoo_t *v = g_cards[0];
    return ((uint32_t) (v->type == VOODOO_2 ? 2 : 1) << 24) | ((uint32_t) (g_ncards == 2) << 20)
           | ((uint32_t) v->fb_size << 8) | (uint32_t) v->texture_size;
}

static osa_snap_ops_t osa_vdoo_ops = {
    .name        = "voodoo",
    .magic       = OSA_VDOO_MAGIC,
    .version     = 2,
    .fingerprint = vdoo_fingerprint,
    .save_stream = vdoo_save_stream,
    .load_stream = vdoo_load_stream,
};

void
osa_snap_voodoo_register(void)
{
    if (g_ncards)   /* Voodoo 가 붙은 판에서만 — 없으면 '미구현' 로그가 사실이다 */
        osa_snap_register(&osa_vdoo_ops);
}
