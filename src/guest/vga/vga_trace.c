/*
 * vga_trace.c — implementation of the VGA activity recorder (see vga_trace.h).
 *
 * Three aggregation rules keep the ring readable and the volume sane.  Each
 * one exists because the raw event stream is dominated by a single repeating
 * access that carries no per-event information:
 *
 *   0x3DA polls   — a retrace-sync loop issues thousands per frame.  What
 *                   matters is "this workload waits for retrace, N times this
 *                   frame", so we count and emit one record per frame.
 *   DAC writes    — a fade step is 768 sequential byte writes to 0x3C9.  What
 *                   matters is "entries [s, s+n) were rewritten, to THESE
 *                   values", so we coalesce a sequential run into one record
 *                   with a CRC of the bytes.  A non-sequential write, an index
 *                   reload, or any other event closes the burst.
 *   VRAM writes   — a screen clear is 64K byte writes through one unchanged
 *                   register configuration.  What matters is the CLASS (the
 *                   register tuple that decides how a byte lands in planes)
 *                   and the address span it covered, so we hold an open epoch
 *                   per class key and emit it when the key changes.
 *
 * WHERE WRITES COME FROM.  Two paths, no overlap: the JIT checks
 * mmio_is_mmio() before mem_write*, so a TRAPPED aperture write reaches us via
 * the MMIO handler (vga_mem_write -> vgatr_vramw) and an UNTRAPPED one via the
 * JIT write funnel (command.h vgatr_note_write -> vgatr_gpa_write).  Together
 * they cover the aperture in either mapping state — plus the LFB, which no
 * legacy-aperture trap could see — without touching the mapping itself.
 *
 * Anything not aggregated is recorded verbatim, in order.  Aggregates are
 * flushed before any verbatim record so the file stays causally ordered.
 */

#include "guest/vga/vga_trace.h"

#if DEBUG_MODE >= 1

#include <stdlib.h>                 /* getenv */
#include "guest/vga/vga_state.h"
#include "fs/meta.h"
#include "tools/tsc.h"
#include "tools/serial.h"
#include "guest/command.h"   /* g_vgatr_gpa — the JIT write funnel hook */

extern UINT64 g_vga_frame_tsc;

int g_vgatr_on = 0;
void (*g_vgatr_gpa)(UINT32 gpa, UINT32 size);
static void vgatr_gpa_write(UINT32 gpa, UINT32 size);

/* 32-byte record.  Fixed layout — tools/decode-vga-trace.py unpacks it. */
typedef struct {
    UINT64 tsc;
    UINT32 frame;
    UINT16 line;
    UINT8  type;
    UINT8  a;
    UINT32 b;
    UINT32 c;
    UINT32 d;
    UINT32 rsv;
} vgatr_rec_t;

/* 1M records = 32 MB.  Storms are folded (see the run aggregator), but a full
 * app session — boot, menus, then minutes of gameplay — still runs past 512K
 * (Hocus overflowed at 757K), and a wrapped trace silently loses theearly phases
 * that the scenario list needs.  Memory is cheap next to re-recording. */
#define VGATR_N   (1024u * 1024u)

typedef struct {
    char   magic[4];        /* "VGTR" */
    UINT32 version;
    UINT32 rec_size;
    UINT32 ring_size;
    UINT32 total;           /* lifetime records; > ring_size means wrapped */
    UINT32 tsc_per_us;
    UINT32 rsv[2];
} vgatr_hdr_t;

/* Header and ring are one object so the dump is a single contiguous write —
 * a separate copy buffer would double a 16 MB footprint for nothing. */
static struct {
    vgatr_hdr_t h;
    vgatr_rec_t rec[VGATR_N];
} g_buf;
#define g_ring  g_buf.rec

static UINT32      g_n;             /* lifetime count (wrap = n > VGATR_N) */
static UINT32      g_frame;

/* ---- raster position ---------------------------------------------------- */

/* Scanline within the current frame, derived from the frame-production anchor
 * the renderer sets (§scanout-cadence).  This is the field that makes a trace
 * replayable: it separates a vblank page flip from a mid-frame split. */
static UINT16 raster_line(void)
{
    if (!g_vga_frame_tsc || !vs.vtotal_usec) return 0xFFFFu;
    UINT64 us = tsc_to_us(tsc_now() - g_vga_frame_tsc);
    if (us >= vs.vtotal_usec) return 0xFFFEu;      /* past frame end (stalled) */
    UINT32 lines = vs.vertical_display_end + 1;
    if (!lines) return 0xFFFFu;
    /* Scale by the visible-line count: the decoder compares against the mode's
     * height, so "line >= height" reads as blanking without extra state. */
    UINT64 l = (us * (UINT64)lines) / vs.vtotal_usec;
    return (UINT16)(l > 0xFFFDu ? 0xFFFDu : l);
}

static vgatr_rec_t *slot(void)
{
    vgatr_rec_t *r = &g_ring[g_n % VGATR_N];
    g_n++;
    r->tsc   = tsc_now();
    r->frame = g_frame;
    r->line  = raster_line();
    r->rsv   = 0;
    return r;
}

/* ---- aggregates --------------------------------------------------------- */

static UINT32 g_poll_n;             /* 0x3DA reads this frame */
static UINT8  g_poll_port;

static UINT32 g_dac_start, g_dac_n, g_dac_crc, g_dac_next;
static int    g_dac_open;

/* Open VRAM epochs for the CURRENT FRAME, one per class.  Closing an epoch on
 * every key change was wrong for the common shape: a renderer that alternates
 * two plane masks down a scanline would emit two records per alternation and
 * bury the ring, while saying nothing a per-frame total does not.  So epochs
 * are keyed and held for the frame, then flushed together at the boundary. */
#define VGATR_VR_SLOTS 24
typedef struct {
    UINT32 key, d, n, lo, hi;
    UINT8  wm, used;
} vr_slot_t;
static vr_slot_t g_vr[VGATR_VR_SLOTS];
static UINT32    g_vr_dropped;      /* writes that found no free slot */

/* Register-write storms, tracked PER TARGET for the current frame.  Mode X
 * writes SR02 once per pixel column and GR04 once per source plane — and it
 * ALTERNATES between them, which is why "N consecutive writes to one target"
 * is the wrong detector: the real workloads interleave two or three storm
 * targets and would slip through it entirely (Hocus buried a 512K ring).
 *
 * So: each target gets a per-frame count.  The first VGATR_RUN_KEEP writes to
 * it stay verbatim — a raster effect is a handful of writes and must keep its
 * per-write scanline — and everything past that folds into one run record for
 * the frame, carrying the count, the value set, and the scanline range. */
#define VGATR_RUN_KEEP  8
#define VGATR_RUN_SLOTS 32
typedef struct {
    UINT32 tgt;                 /* (port<<16)|index */
    UINT32 n;                   /* writes this frame */
    UINT32 vals;                /* OR | (AND<<8) | (first<<16) | (last<<24) */
    UINT32 l0, l1;              /* scanline range of the folded part */
    UINT8  used, folding;
} run_slot_t;
static run_slot_t g_run[VGATR_RUN_SLOTS];

static UINT32 crc32_upd(UINT32 crc, UINT8 b)
{
    crc ^= b;
    for (int k = 0; k < 8; k++)
        crc = (crc >> 1) ^ (0xEDB88320u & (UINT32)(-(INT32)(crc & 1u)));
    return crc;
}

static void flush_poll(void)
{
    if (!g_poll_n) return;
    vgatr_rec_t *r = slot();
    r->type = VGATR_POLL; r->a = g_poll_port;
    r->b = 0; r->c = g_poll_n; r->d = 0;
    g_poll_n = 0;
}

static void flush_dac(void)
{
    if (!g_dac_open) return;
    vgatr_rec_t *r = slot();
    r->type = VGATR_DACBURST; r->a = 0;
    r->b = g_dac_start; r->c = g_dac_n; r->d = ~g_dac_crc;
    g_dac_open = 0;
}

static void flush_vram(void)
{
    for (UINT32 i = 0; i < VGATR_VR_SLOTS; i++) {
        vr_slot_t *v = &g_vr[i];
        if (!v->used) continue;
        vgatr_rec_t *r = slot();
        r->type = VGATR_VRAM; r->a = v->wm;
        r->b = v->key; r->c = v->n; r->d = v->d;
        r = slot();
        r->type = VGATR_VSPAN; r->a = 0;
        r->b = v->lo; r->c = v->hi; r->d = g_vr_dropped;
        v->used = 0;
    }
    g_vr_dropped = 0;
}

static void flush_run(void)
{
    for (UINT32 i = 0; i < VGATR_RUN_SLOTS; i++) {
        run_slot_t *v = &g_run[i];
        if (!v->used) continue;
        if (v->folding) {
            vgatr_rec_t *r = slot();
            r->type = VGATR_RUN;
            r->a = (UINT8)(v->tgt >> 16);
            r->b = v->tgt & 0xFFFFu;
            r->c = v->n;
            r->d = v->vals;
            r->line = (UINT16)v->l0;    /* first line of the folded part... */
            r->rsv  = v->l1;            /* ...and the last */
        }
        v->used = 0;
    }
}

/* Two flush scopes.  A verbatim record only needs the ORDERED aggregates
 * closed (a DAC burst and a register storm are sequences, so they must not
 * straddle a later event).  The per-frame totals — VRAM classes, poll count —
 * close at the frame boundary, which is what makes them per-frame. */
static void flush_ordered(void) { flush_dac(); }
static void flush_all(void) { flush_ordered(); flush_run(); flush_vram(); flush_poll(); }

/* ---- public API --------------------------------------------------------- */

void vgatr_init(void)
{
    const char *e = getenv("VGATRACE");
    g_vgatr_on = (e && *e && *e != '0');
    /* Arm the JIT write funnel (command.h).  This replaces the forced aperture
     * trap: same writes, no mapping change, and it also sees the LFB. */
    g_vgatr_gpa = g_vgatr_on ? vgatr_gpa_write : 0;
    /* §store-native — 기록기가 켜지면 JIT 의 네이티브 store 를 끈다: 그 경로는
     * vgatr_note_write 를 안 거치므로 VRAM 쓰기가 기록에서 통째로 빠진다. */
    { extern void jit_store_native_refresh(void); jit_store_native_refresh(); }
    if (g_vgatr_on)
        serial_printf("[vgatr] armed (%u-record ring, %u bytes)\n",
                      VGATR_N, (UINT32)sizeof g_ring);
}

void vgatr_regw(UINT16 port, UINT8 value)
{
    if (!g_vgatr_on) return;

    /* DAC data: coalesce a sequential run.  vs.pel.write_data_register is the
     * index BEFORE this byte lands (we are called at the top of the write),
     * and write_data_cycle tells us where in the R/G/B triplet we are. */
    if (port == 0x03C9) {
        UINT32 idx = (UINT32)vs.pel.write_data_register * 3u
                   + vs.pel.write_data_cycle;
        if (g_dac_open && idx == g_dac_next) {
            g_dac_crc = crc32_upd(g_dac_crc, value);
            g_dac_n++; g_dac_next = idx + 1;
            return;
        }
        flush_dac();
        g_dac_open  = 1;
        g_dac_start = idx;
        g_dac_n     = 1;
        g_dac_next  = idx + 1;
        g_dac_crc   = crc32_upd(0xFFFFFFFFu, value);
        return;
    }

    /* Writes that only SELECT a register are addressing, not events: the data
     * write that follows already carries the index (we read it from the state
     * below).  Folding them away is not just noise reduction — `out dx,ax` to
     * an index port, the idiom this era's code is written in, otherwise makes
     * every consecutive target differ and defeats the storm aggregator. */
    switch (port) {
    case 0x03C4: case 0x03CE: case 0x03D4: case 0x03B4:
    case 0x03C7: case 0x03C8:
        /* Re-indexing does NOT end a burst: a palette loop rewrites the index
         * before every entry, and the next data write checks continuity itself
         * (a real jump breaks the burst there). */
        return;
    case 0x03C0:
        if (!vs.attribute_ctrl.flip_flop) return;
        break;
    default: break;
    }

    /* Index for the indexed files.  We are called before the write, so the
     * address register still holds the index this data byte belongs to. */
    UINT32 idx = 0xFFFFu;
    switch (port) {
    case 0x03C5:                     idx = vs.sequencer.index;         break;
    case 0x03CF:                     idx = vs.graphics_ctrl.index;     break;
    case 0x03B5: case 0x03D5:        idx = vs.CRTC.address;            break;
    case 0x03C0:                     idx = vs.attribute_ctrl.address;  break;
    default: break;
    }

    UINT32 tgt = ((UINT32)(port & 0xFF) << 16) | (idx & 0xFFFFu);

    run_slot_t *v = NULL, *free_run = NULL;
    for (UINT32 i = 0; i < VGATR_RUN_SLOTS; i++) {
        if (!g_run[i].used) { if (!free_run) free_run = &g_run[i]; continue; }
        if (g_run[i].tgt == tgt) { v = &g_run[i]; break; }
    }
    if (!v && free_run) {
        v = free_run;
        v->used = 1; v->folding = 0; v->tgt = tgt; v->n = 0;
        v->vals = 0; v->l0 = 0xFFFFu; v->l1 = 0xFFFFu;
    }

    if (v) {
        v->n++;
        if (v->folding || v->n > VGATR_RUN_KEEP) {
            UINT16 ln = raster_line();
            if (!v->folding) {                  /* first folded write */
                v->folding = 1;
                v->vals = (UINT32)value | ((UINT32)value << 8)
                        | ((UINT32)value << 16) | ((UINT32)value << 24);
            } else {
                v->vals = (v->vals & ~0xFFu)   | ((v->vals | value) & 0xFFu);
                v->vals = (v->vals & ~0xFF00u) | ((((v->vals >> 8) & value) & 0xFFu) << 8);
                v->vals = (v->vals & 0x00FFFFFFu) | ((UINT32)value << 24);
            }
            if (ln < 0xFFFEu) {
                if (v->l0 == 0xFFFFu) v->l0 = ln;
                v->l1 = ln;
            }
            return;                             /* folded — no verbatim record */
        }
    }

    /* Verbatim: an ordered aggregate must not straddle it. */
    flush_ordered();

    vgatr_rec_t *r = slot();
    r->type = VGATR_REGW;
    r->a = (UINT8)(port & 0xFF);
    r->b = idx;
    r->c = value;
    r->d = 0;
}

void vgatr_poll(UINT16 port)
{
    if (!g_vgatr_on) return;
    g_poll_port = (UINT8)(port & 0xFF);
    g_poll_n++;
}

/* Guest-physical write seen at the JIT funnel (command.h vgatr_note_write).
 * Filters to the video windows and hands the aperture ones to the classifier;
 * LFB / high-aperture writes get their own class, since no legacy-aperture trap
 * could ever have seen them. */
static void vgatr_gpa_write(UINT32 gpa, UINT32 size)
{
    if (gpa >= 0xA0000u && gpa < 0xC0000u) { vgatr_vramw(gpa, size); return; }
    UINT32 lfb = vs.vbe.base_address;
    if (!lfb) return;
    if (gpa >= lfb && gpa < lfb + vs.memsize) {
        /* Linear framebuffer: no plane pipeline, so the class is just "linear
         * store at this depth"; the span is what a scenario reproduces. */
        vr_slot_t *free_slot = NULL;
        UINT32 key = VGATR_KEY_LFB | ((UINT32)vs.vbe.bpp << 8);
        for (UINT32 i = 0; i < VGATR_VR_SLOTS; i++) {
            vr_slot_t *v = &g_vr[i];
            if (!v->used) { if (!free_slot) free_slot = v; continue; }
            if (v->key == key) {
                v->n += size;
                if (gpa - lfb < v->lo) v->lo = gpa - lfb;
                if (gpa - lfb + size - 1 > v->hi) v->hi = gpa - lfb + size - 1;
                return;
            }
        }
        if (!free_slot) { g_vr_dropped += size; return; }
        free_slot->used = 1; free_slot->key = key; free_slot->d = 0;
        free_slot->wm = 0xFF;                       /* not a VGA write mode */
        free_slot->n = size;
        free_slot->lo = gpa - lfb; free_slot->hi = gpa - lfb + size - 1;
    }
}

void vgatr_vramw(UINT32 addr, UINT32 size)
{
    if (!g_vgatr_on) return;

    /* The class key IS the answer to "how does a written byte become pixels".
     * Two workloads that share a key exercise the same device path; the
     * verifier needs one scenario per distinct key, not per app. */
    UINT32 key =
        ((UINT32)(vs.graphics_ctrl.write_mode & 3u))
      | ((UINT32)(vs.graphics_ctrl.shift_reg  & 3u) << 2)
      | ((UINT32)(vs.sequencer.chain_four     & 1u) << 4)
      | ((UINT32)(vs.graphics_ctrl.chain_odd_even & 1u) << 5)
      | ((UINT32)(vs.sequencer.odd_even       & 1u) << 6)
      | ((UINT32)(vs.graphics_ctrl.memory_mapping & 3u) << 7)
      | ((UINT32)(vs.sequencer.map_mask       & 0xFu) << 9)
      | ((UINT32)(vs.graphics_ctrl.set_reset  & 0xFu) << 13)
      | ((UINT32)(vs.graphics_ctrl.enable_set_reset & 0xFu) << 17)
      | ((UINT32)(vs.graphics_ctrl.raster_op  & 3u) << 21)
      | ((UINT32)(vs.graphics_ctrl.data_rotate & 7u) << 23)
      | ((UINT32)(vs.graphics_ctrl.read_mode  & 1u) << 26)
      | ((UINT32)(vs.graphics_ctrl.read_map_select & 3u) << 27);
    UINT32 dk = (UINT32)vs.graphics_ctrl.bitmask;

    vr_slot_t *free_slot = NULL;
    for (UINT32 i = 0; i < VGATR_VR_SLOTS; i++) {
        vr_slot_t *v = &g_vr[i];
        if (!v->used) { if (!free_slot) free_slot = v; continue; }
        if (v->key == key && v->d == dk) {
            v->n += size;
            if (addr < v->lo) v->lo = addr;
            if (addr + size - 1 > v->hi) v->hi = addr + size - 1;
            return;
        }
    }
    if (!free_slot) {           /* >24 classes in one frame: count, don't lie */
        g_vr_dropped += size;
        return;
    }
    free_slot->used = 1;
    free_slot->key = key; free_slot->d = dk;
    free_slot->wm = vs.graphics_ctrl.write_mode;
    free_slot->n = size; free_slot->lo = addr; free_slot->hi = addr + size - 1;
}

void vgatr_mode(UINT16 w, UINT16 h, UINT8 bpp, UINT8 kind, UINT16 flags,
                UINT32 vtotal_us)
{
    if (!g_vgatr_on) return;
    /* Called every frame; only the CHANGE is an event.  Dedup lives here and
     * not at the call site so the caller stays one unconditional statement. */
    static UINT32 last_b = 0xFFFFFFFFu, last_c = 0xFFFFFFFFu;
    UINT32 nb = (UINT32)w | ((UINT32)h << 16);
    UINT32 nc = (UINT32)bpp | ((UINT32)kind << 8) | ((UINT32)flags << 16);
    if (nb == last_b && nc == last_c) return;
    last_b = nb; last_c = nc;

    flush_all();
    vgatr_rec_t *r = slot();
    r->type = VGATR_MODE; r->a = kind;
    r->b = (UINT32)w | ((UINT32)h << 16);
    r->c = (UINT32)bpp | ((UINT32)kind << 8) | ((UINT32)flags << 16);
    r->d = vtotal_us;
}

void vgatr_blt(UINT8 rop, UINT8 mode, UINT8 bpp, UINT16 w, UINT16 h, UINT32 dst)
{
    if (!g_vgatr_on) return;
    flush_all();
    vgatr_rec_t *r = slot();
    r->type = VGATR_BLT; r->a = rop;
    r->b = (UINT32)mode | ((UINT32)bpp << 8);
    r->c = (UINT32)w | ((UINT32)h << 16);
    r->d = dst;
}

void vgatr_map(UINT8 state, UINT16 flags, UINT32 map_mask)
{
    if (!g_vgatr_on) return;
    /* Ordered aggregates only: a mapping change is not a frame boundary, and
     * closing the per-frame tables here would defeat the whole point of them. */
    flush_ordered();
    vgatr_rec_t *r = slot();
    r->type = VGATR_MAP; r->a = state;
    r->b = flags; r->c = map_mask; r->d = 0;
}

void vgatr_frame(void)
{
    if (!g_vgatr_on) return;
    flush_all();                    /* per-frame poll count lands here */
    g_frame++;
    vgatr_rec_t *r = slot();
    r->type = VGATR_FRAME; r->a = 0;
    r->b = 0; r->c = g_frame; r->d = 0;
}

void vgatr_note(UINT32 tag)
{
    if (!g_vgatr_on) return;
    flush_all();
    vgatr_rec_t *r = slot();
    r->type = VGATR_NOTE; r->a = 0;
    r->b = tag; r->c = 0; r->d = 0;
}

void vgatr_dump(const char *path)
{
    if (!g_vgatr_on) { serial_printf("[vgatr] not armed\n"); return; }
    flush_all();

    vgatr_hdr_t *h = &g_buf.h;
    h->magic[0]='V'; h->magic[1]='G'; h->magic[2]='T'; h->magic[3]='R';
    h->version    = 1;
    h->rec_size   = (UINT32)sizeof(vgatr_rec_t);
    h->ring_size  = VGATR_N;
    h->total      = g_n;
    h->tsc_per_us = (UINT32)tsc_per_us;
    h->rsv[0] = h->rsv[1] = 0;

    /* Unwrapped traces (the normal case) write only what was recorded, so a
     * short session is a small file. */
    UINT32 live = (g_n < VGATR_N) ? g_n : VGATR_N;
    UINT32 off  = (UINT32)sizeof(vgatr_hdr_t) + live * (UINT32)sizeof(vgatr_rec_t);

    EFI_STATUS st = meta_write_file(path, &g_buf, off);
    serial_printf("[vgatr] dumped %lu records (%u bytes) -> %a st=%lx\n",
                  (UINT64)g_n, off, path, (UINT64)st);
}

#endif /* DEBUG_MODE >= 1 */
