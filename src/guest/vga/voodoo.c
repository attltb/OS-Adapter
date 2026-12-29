/*
 * voodoo.c — the Voodoo add-on on this machine: PCI function, MMIO window, options, scan-out.
 * See voodoo.h.
 */

#include "guest/vga/voodoo.h"
#include "guest/machine.h"   /* P2 — machine_pci_slot_parent */
#include "guest/mmio.h"
#include "guest/pci/pci_emu.h"
#include "tools/gtime.h"
#include "tools/serial.h"
#include "tools/snapshot.h"
#include "fs/meta.h"
#include "tools/tsc.h"
#include "kvm.h"
#include <stdlib.h>
#include <string.h>

typedef struct device_t device_t;
extern const device_t voodoo_device;
extern void *voodoo_card_entry(const device_t *d);
extern void  voodoo_host_start_timers(void);
extern int   voodoo_host_scanout(UINT32 **pix, int *stride, int *w, int *h, unsigned *frame);

static voodoo_cfg_t g_cfg;

unsigned long long voodoo_host_now_us(void) { return guest_now() / tsc_per_us; }

/* §turbo — decided at each frame's first line, on the wall clock (one guest frame ≈ 16 ms is enough
 * to judge: nothing can show faster than the presenter's refresh).  Dirty lines stay dirty. */
int voodoo_host_turbo_skip_draw(int line)
{
    static UINT64 last;
    static int skip;
    if (!g_turbo) return 0;
    if (line == 0) {
        const UINT64 w = tsc_rdtsc();
        skip = w - last < 16000ull * tsc_per_us;
        if (!skip) last = w;
    }
    return skip;
}

void voodoo_host_log(const char *s) { serial_printf("[VOODOO] %a\n", s); }

int voodoo_host_option(const char *name)
{
    static const struct { const char *n; int v; } fixed[] = {
        { "bilinear", 1 }, { "dithersub", 1 }, { "dacfilter", 0 }, { "recompiler", 1 },
    };
    for (UINTN i = 0; i < sizeof fixed / sizeof fixed[0]; i++) {
        const char *a = fixed[i].n, *b = name;
        while (*a && *a == *b) { a++; b++; }
        if (!*a && !*b) return fixed[i].v;
    }
#define IS(s) ({ const char *a_ = (s), *b_ = name; while (*a_ && *a_ == *b_) { a_++; b_++; } !*a_ && !*b_; })
    if (IS("type"))               return g_cfg.model == 2 ? 2 : 0;   /* VOODOO_1 = 0 · VOODOO_2 = 2 */
    if (IS("framebuffer_memory")) return g_cfg.fb_mb;
    if (IS("texture_memory"))     return g_cfg.tex_mb;
    if (IS("render_threads"))     return g_cfg.threads;
    if (IS("sli"))                return g_cfg.sli;
    serial_printf("[VOODOO] unknown option %a\n", name);
    return 0;
}

/* ---- MMIO ---- */
static UINT32 pend_addr, pend_val, pend_mask;   /* §qword-bytes */

typedef struct {
    UINT16 (*rw)(UINT32, void *);
    UINT32 (*rl)(UINT32, void *);
    void   (*ww)(UINT32, UINT16, void *);
    void   (*wl)(UINT32, UINT32, void *);
    void   *priv;
    int     handle;
    UINT32  base;
} mapping_t;                  /* the first fields of the shim's mem_mapping_t */

/* ---- §vd-status-ram — 첫 페이지 (status · fbiInit · vRetrace …) 의 읽기 전용 RAM 사본 (HV 축) ----
 *   3dfx 드라이버는 status (오프셋 0) 를 «횟수로» 수십만 번 읽는다 (Win98 로그온 뒤 ~41 만 번 · 99.5 % 가 status ·
 *   DESIGN-HV-EXITS §4).  HV 에선 읽기마다 exit (≈11 µs).  카드가 한가하고 같은 값의 status 읽기가 이어지면 그 페이지를
 *   읽기 전용 RAM 으로 비춘다 (KVM 만 — JIT 은 늘 이 핸들러).  사본의 정확도:
 *   · 카드 상태는 세 길로만 바뀐다 — 게스트 쓰기 (모두 exit → 여기서 사본을 끈다) · FIFO/렌더 스레드 (한가할 때만 켜고, 타이머가
 *     한가하지 않음을 보면 끈다) · 타이머 스레드 (줄 · 귀선 · swap · 수평 위치의 `tsc` — 그 스레드가 한 바퀴 돌 때마다 사본을 다시
 *     쓴다).  타이머가 만드는 값은 trap 판에서도 그 바퀴 단위로만 바뀌므로 같은 정밀도다.
 *   · 읽기의 부작용 (FIFO 비우기 · 깨우기) 은 한가할 때 할 일이 없다.
 *   `VOODOO_STATUS_RAM=0` 이면 끈다 (대조축). */
static UINT32 g_sr_need = 64;                /* 같은 값 status 연속 읽기 수 — `VOODOO_SR_RUN` (시험: 1 이면 수시로 건다) */
static UINT32    *g_sr_page;                 /* 4 KB — 레지스터 1 KB 그림 넷 (읽기는 addr & 0x3fc 로 갈린다) */
static mapping_t *g_sr_map;                  /* 비추고 있는 창 (NULL = 끔) */
static mapping_t *g_sr_cand;                 /* 이어 읽는 창 */
static UINT32     g_sr_run, g_sr_last;
static int        g_sr_enable = -1;
static UINT64     g_sr_enters, g_sr_leaves;
extern UINT32 voodoo_host_reg_peek(UINT32 (*rl)(UINT32, void *), void *priv, UINT32 addr);
extern int    voodoo_host_idle(UINT32 (*rl)(UINT32, void *), void *priv);

/* ---- §vd-coalesce — 화면 (LFB) · 텍스처 · 명령 큐 (CMDFIFO) 쓰기를 HV 의 링으로 (kvm.c §hv-coalesce · 12-30) ----
 *   HV 에선 쓰기 하나가 사용자 공간 exit 였다 (Test Drive 6 동영상 한 장 15 만 번 → 초당 1–2 장).  셋 다 게스트에 되돌려 줄 것도
 *   매핑을 바꿀 것도 없다; 읽기와 레지스터 쓰기는 exit 이고 그 전에 링이 차례대로 비워진다.
 *   · 명령 큐 구역 (+200000) 은 게스트가 CMDFIFO 를 켠 동안만 — 꺼져 있으면 그 칸은 레지스터의 다른 이름이다.
 *   · 상태 사본 (§vd-status-ram) 은 명령 큐 구역이 서 있으면 안 건다: 사본 읽기는 exit 가 아니라 링이 남아 있어도 «큐가 비었다» 로
 *     읽히고, 게스트가 아직 안 읽은 자리를 덮는다.  LFB · 텍스처는 순서만 지켜지면 되므로 상관없다.
 *   · 꼬리: 게스트가 쓰고 나서 커널 안에서 쉬면 비울 계기가 없다 → 타이머 스레드가 한 바퀴 (~200 µs) 동안 안 비워진 링을 보면
 *     vCPU 를 걷어낸다.
 *   ★HYBRID 에서도 건다 (사용자 12-30): 안 묶으면 계산 + 쓰기가 섞인 장면에서 HV 의 고점을 못 내고, HV 가 느린 것만 보여 바로잡을 길도
 *     없다.  묶어서 생기는 헛걸음은 §fx-futile-hv 가 제한한다.  `VOODOO_COALESCE=0` = 끔 (대조축). */
#define VDC_MAPS 4
static struct { mapping_t *m; UINT32 base; int handle; BOOLEAN on, cf; } g_vdc[VDC_MAPS];
static BOOLEAN vdc_enabled(void)
{
    static int en = -1;
    if (en < 0) { const char *e = getenv("VOODOO_COALESCE"); en = !(e && e[0] == '0'); }
    return en != 0;
}
extern int voodoo_host_cmdfifo_on(UINT32 (*rl)(UINT32, void *), void *priv);
static void vdc_sync(void)                       /* 명령 큐가 켜졌나 · 꺼졌나 */
{
    for (int i = 0; i < VDC_MAPS; i++) {
        if (!g_vdc[i].on) continue;
        BOOLEAN want = voodoo_host_cmdfifo_on(g_vdc[i].m->rl, g_vdc[i].m->priv) != 0;
        if (want == g_vdc[i].cf) continue;
        g_vdc[i].cf = want;
        kvm_backend_coalesce_zone(g_vdc[i].base + 0x200000u, 0x200000u, want);
    }
}
static BOOLEAN vdc_cmdfifo(const mapping_t *m)
{
    for (int i = 0; i < VDC_MAPS; i++) if (g_vdc[i].on && g_vdc[i].cf && g_vdc[i].m == m) return TRUE;
    return FALSE;
}
static void vdc_map(mapping_t *m, UINT32 base, UINT32 size, int handle)
{
    if (!vdc_enabled() || size != 0x1000000u || handle < 0) return;
    for (int i = 0; i < VDC_MAPS; i++) {
        if (g_vdc[i].on) continue;
        g_vdc[i].m = m; g_vdc[i].base = base; g_vdc[i].handle = handle; g_vdc[i].cf = FALSE; g_vdc[i].on = TRUE;
        kvm_backend_coalesce_zone(base + 0x400000u, 0xC00000u, TRUE);
        vdc_sync();
        return;
    }
}
static void vdc_unmap(int handle)
{
    for (int i = 0; i < VDC_MAPS; i++) {
        if (!g_vdc[i].on || g_vdc[i].handle != handle) continue;
        if (g_vdc[i].cf) kvm_backend_coalesce_zone(g_vdc[i].base + 0x200000u, 0x200000u, FALSE);
        kvm_backend_coalesce_zone(g_vdc[i].base + 0x400000u, 0xC00000u, FALSE);
        g_vdc[i].on = FALSE;
    }
}
static void vdc_tail(void)                       /* 타이머 스레드 */
{
    extern BOOLEAN kvm_coalesced_pending(void); extern UINT64 kvm_coalesced_count(void); extern void bsp_kick(void);
    static UINT64 last; static BOOLEAN was;
    BOOLEAN p = kvm_coalesced_pending();
    UINT64  n = kvm_coalesced_count();
    if (p && was && n == last) { bsp_kick(); p = FALSE; }
    was = p; last = n;
}

static void sr_fill(mapping_t *m)
{
    UINT32 img[256];
    for (UINT32 i = 0; i < 256; i++) img[i] = voodoo_host_reg_peek(m->rl, m->priv, i << 2);
    for (UINT32 c = 0; c < 4; c++)
        for (UINT32 i = 0; i < 256; i++) __atomic_store_n(&g_sr_page[c * 256 + i], img[i], __ATOMIC_RELAXED);
}
static void sr_leave(void)
{
    if (!__atomic_load_n(&g_sr_map, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&g_sr_map, NULL, __ATOMIC_RELEASE);
    kvm_backend_ro_page(0, NULL);
    g_sr_leaves++;
}
static void sr_enter(mapping_t *m)
{
    if (!g_sr_page) {
        if (posix_memalign((void **)&g_sr_page, 4096, 4096)) { g_sr_page = NULL; g_sr_enable = 0; return; }
        memset(g_sr_page, 0xFF, 4096);
    }
    sr_fill(m);
    __atomic_store_n(&g_sr_map, m, __ATOMIC_RELEASE);
    kvm_backend_ro_page(m->base, g_sr_page);
    if (g_sr_enters++ < 3)
        serial_printf("[VOODOO] §vd-status-ram: %x 의 첫 페이지를 RAM 사본으로 (status %x)\n", (UINT64)m->base, (UINT64)g_sr_page[0]);
}
/* 타이머 스레드가 한 바퀴 돌 때마다 (voodoo_host.c timer_thread). */
void voodoo_host_sr_refresh(void)
{
    if (vdc_enabled()) vdc_tail();               /* §vd-coalesce */
    mapping_t *m = __atomic_load_n(&g_sr_map, __ATOMIC_ACQUIRE);
    if (!m) return;
    if (!voodoo_host_idle(m->rl, m->priv)) { sr_leave(); return; }   /* 한가하지 않으면 읽기 부작용이 다시 뜻을 가진다 */
    sr_fill(m);
}
static void sr_note_read(mapping_t *m, UINT32 addr, UINT32 size, UINT32 val)
{
    if (g_sr_enable < 0) {
        const char *e = getenv("VOODOO_STATUS_RAM"), *r = getenv("VOODOO_SR_RUN");
        g_sr_enable = !(e && e[0] == '0');
        if (r && atoi(r) > 0) g_sr_need = (UINT32)atoi(r);
    }
    if (!g_sr_enable) return;
    if (addr != 0 || size != 4 || m != g_sr_cand || val != g_sr_last) {
        g_sr_cand = m; g_sr_last = val;
        g_sr_run = (addr == 0 && size == 4) ? 1 : 0;
        if (g_sr_run < g_sr_need) return;
    }
    if (++g_sr_run >= g_sr_need && !__atomic_load_n(&g_sr_map, __ATOMIC_ACQUIRE) && !vdc_cmdfifo(m)
        && voodoo_host_idle(m->rl, m->priv)) {
        g_sr_run = 0;
        sr_enter(m);
    }
}

JIT_ABI static UINT32 v_read(void *ctx, UINT32 addr, UINT32 size)
{
    mapping_t *m = ctx;
    if (size == 4) { UINT32 v = m->rl(addr, m->priv); sr_note_read(m, addr, size, v); return v; }
    g_sr_run = 0;
    if (size == 2) return m->rw(addr, m->priv);
    /* The core has no byte path (86Box maps NULL there); a byte comes out of its word. */
    return (m->rw(addr & ~1u, m->priv) >> ((addr & 1u) * 8u)) & 0xFF;
}

JIT_ABI static void v_write(void *ctx, UINT32 addr, UINT32 value, UINT32 size)
{
    mapping_t *m = ctx;
    g_sr_run = 0;
    sr_leave();                                   /* §vd-status-ram — 쓰기는 카드 상태를 바꾼다 */
    if (size == 4) {
        m->wl(addr, value, m->priv);
        if ((addr & 0xE003FCu) == 0x24Cu) vdc_sync();   /* §vd-coalesce — fbiInit7 (CMDFIFO 켜기) */
    }
    else if (size == 2) m->ww(addr, (UINT16)value, m->priv);
    else {
        /* §qword-bytes: the bus hands an 8-byte store (Glide sends vertices with x87/MMX qwords) to
         * a device byte by byte.  The card has no byte path, as 86Box models it, and there such a
         * store arrives as two dwords, so whole dwords are put back together here: dropping the
         * bytes loses CMDFIFO packets.  A byte that never completes a dword is still ignored. */
        const UINT32 dw = addr & ~3u, sh = (addr & 3u) * 8u;
        if (dw != pend_addr || !pend_mask) {
            pend_addr = dw; pend_val = 0; pend_mask = 0;
        }
        pend_val  = (pend_val & ~(0xFFu << sh)) | ((value & 0xFFu) << sh);
        pend_mask |= 1u << (addr & 3u);
        if (pend_mask == 0xF) {
            pend_mask = 0;
            m->wl(dw, pend_val, m->priv);
        }
    }
}

int voodoo_host_mmio_map(UINT32 base, UINT32 size, void *ctx)
{
    sr_leave(); g_sr_run = 0;                      /* §vd-status-ram — 창이 옮겨 간다 */
    int h = mmio_register(base, size, base & 0, ctx, v_read, v_write);
    vdc_map(ctx, base, size, h);                   /* §vd-coalesce */
    serial_printf("[VOODOO] window at %x\n", (UINT64)base);
    return h;
}

void voodoo_host_mmio_unmap(int handle) { sr_leave(); g_sr_run = 0; vdc_unmap(handle); mmio_unregister(handle); }

/* ---- PCI ---- */
#define VOODOO_PCI_DEV 0x0B           /* board slot 3, where 86Box puts it; a second card takes slot 4 */


typedef UINT8 (*core_rd_t)(int, int, int, void *);
typedef void  (*core_wr_t)(int, int, int, UINT8, void *);
static struct { pci_device_t *d; core_wr_t wr; void *priv; } g_cards[2];
static int g_ncards;

static void cfg_write(pci_device_t *dev, UINT8 reg, UINT8 old_val, UINT8 new_val)
{
    (void)old_val;
    for (int i = 0; i < g_ncards; i++)
        if (g_cards[i].d == dev)
            g_cards[i].wr(0, reg, 1, new_val, g_cards[i].priv);
}

void voodoo_host_pci_add(core_rd_t rd, core_wr_t wr, void *priv)
{
    pci_device_t *d;
    if (g_ncards >= 2 || !(d = pci_add_device_behind(machine_pci_slot_parent(), machine_pci_slot_dev(3 + g_ncards), 0))) {   /* P2: an add-in slot */
        serial_print("[VOODOO] no PCI slot\n");
        return;
    }
    for (int a = 0; a < 0x44; a++)
        d->config[a] = rd(0, a, 1, priv);
    pci_set_writable(d, 0x04, 0x02);
    pci_set_writable(d, 0x13, 0xFF);
    pci_set_writable(d, 0x3C, 0xFF);
    pci_set_writable(d, 0x40, 0xFF);
    pci_set_writable(d, 0x41, 0x0F);
    pci_set_writable(d, 0x42, 0xFF);
    pci_set_writable(d, 0x43, 0xFF);
    d->write_cb = cfg_write;
    g_cards[g_ncards].d = d;
    g_cards[g_ncards].wr = wr;
    g_cards[g_ncards].priv = priv;
    g_ncards++;
}

/* ---- scan-out ---- */
BOOLEAN voodoo_shown(void)
{
    UINT32 *pix; int stride, w, h; unsigned frame;
    return g_ncards && voodoo_host_scanout(&pix, &stride, &w, &h, &frame);
}

BOOLEAN voodoo_scanout(surface_t *inner)
{
    UINT32 *pix;
    int stride, w, h;
    unsigned frame;
    if (!g_ncards || !voodoo_host_scanout(&pix, &stride, &w, &h, &frame))
        return FALSE;
    if ((UINT32)w > inner->w) w = (int)inner->w;
    if ((UINT32)h > inner->h) h = (int)inner->h;
    for (int y = 0; y < h; y++) {
        const UINT32 *src = pix + (UINTN)y * (UINTN)stride;
        UINT32 *dst = inner->pixels + (UINTN)y * inner->stride;
        for (int x = 0; x < w; x++)
            dst[x] = src[x] | 0xFF000000u;
    }
    inner->used.x = 0; inner->used.y = 0;
    inner->used.w = (UINT32)w; inner->used.h = (UINT32)h;
    inner->dirty = inner->used;
    return TRUE;
}

/* ---- snapshot ----
 * The card's state, MMIO window included, is voodoo_host.c's; here is only the file.  An 8-byte store
 * (§qword-bytes) is one guest instruction and the guest stops between those, so nothing is pending. */
extern unsigned long long voodoo_host_snap_size(void);
extern int voodoo_host_snap_save(int (*put)(void *, const void *, UINT32), void *ctx);
extern int voodoo_host_snap_load(int (*get)(void *, void *, UINT32), void *ctx);

static int snap_put(void *f, const void *p, UINT32 n)
{
    return EFI_ERROR(meta_write(f, p, n)) ? -1 : 0;
}
static int snap_get(void *f, void *p, UINT32 n)
{
    UINTN got = 0;
    EFI_STATUS st = meta_read(f, p, n, &got);
    return (EFI_ERROR(st) || got != n) ? -1 : 0;
}
static UINT32 snap_size(void) { return (UINT32)voodoo_host_snap_size(); }
static UINT32 snap_fingerprint(void)
{
    return ((UINT32)g_cfg.model << 24) | ((UINT32)g_cfg.sli << 20) | ((UINT32)g_cfg.fb_mb << 8) | (UINT32)g_cfg.tex_mb;
}
static EFI_STATUS snap_save(struct meta_file *f)
{
    return voodoo_host_snap_save(snap_put, f) ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}
static EFI_STATUS snap_load(struct meta_file *f, UINT32 size)
{
    extern const char *voodoo_host_snap_why;
    if ((unsigned long long)size != voodoo_host_snap_size()) {
        serial_printf("[SNAP] Reject: voodoo module %d B, this card %d B\n",
                      (INT64)size, (INT64)voodoo_host_snap_size());
        return EFI_COMPROMISED_DATA;
    }
    if (voodoo_host_snap_load(snap_get, f)) {
        serial_printf("[SNAP] Reject: voodoo %s\n", voodoo_host_snap_why);
        return EFI_COMPROMISED_DATA;
    }
    pend_mask = 0;
    vdc_sync();                                    /* §vd-coalesce — 명령 큐가 켜진 판일 수 있다 */
    return EFI_SUCCESS;
}
static snapshot_device_ops_t k_snap = {
    .name = "voodoo", .magic = 0x4F4F4456U, .version = 2, .size = snap_size,
    .fingerprint = snap_fingerprint, .save_stream = snap_save, .load_stream = snap_load,
};

/* The Voodoo3's engine (DESIGN-P4-CLASS §4 V3) — the same core, no PCI function or window of its
 * own (banshee.c owns the card).  86Box banshee: render_threads default 2. */
extern int bcore_init(UINT8 *vram, UINT32 vram_bytes, UINT8 *changedvram);
int voodoo_banshee_start(UINT8 *vram, UINT32 vram_bytes, UINT8 *changedvram)
{
    static BOOLEAN done;
    if (done) return 0;
    done = TRUE;
    g_cfg.model = 3; g_cfg.threads = 2;
    if (bcore_init(vram, vram_bytes, changedvram)) return -1;
    voodoo_host_start_timers();
    serial_printf("[VOODOO] Voodoo3 engine (2D · 3D) over %d MB VRAM, %d render threads\n",
                  (INT64)(vram_bytes >> 20), (INT64)g_cfg.threads);
    return 0;
}

void voodoo_dev_init(const voodoo_cfg_t *cfg)
{
    static BOOLEAN done;
    if (done)
        return;
    done = TRUE;
    g_cfg = *cfg;
    voodoo_card_entry(&voodoo_device);
    voodoo_host_start_timers();
    snapshot_register(&k_snap);
    serial_printf("[VOODOO] %a, %d MB frame buffer, %d MB texture, %d render thread(s)%a\n",
                  cfg->model == 2 ? "Voodoo 2" : "Voodoo Graphics", (INT64)cfg->fb_mb, (INT64)cfg->tex_mb,
                  (INT64)cfg->threads, cfg->sli ? ", SLI" : "");
}
