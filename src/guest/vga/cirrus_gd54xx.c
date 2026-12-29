/*
 * cirrus_gd54xx.c — Cirrus Logic GD54xx card layer on the svga_core engine.
 *
 * P1 lands the A0000 memory datapath: every guest access to 0xA0000-0xBFFFF
 * is full-trapped (cirrus_mem_mapping_update) and funnelled through the
 * 86Box gd54xx_write/read gate into the plane-interleaved svga_core engine.
 * There is intentionally NO EPT-direct fast-path — the interleaved store
 * vram[(o<<2)|plane] is not a page remap (plan R3).
 *
 * Register inputs: until P2 ports gd54xx_out/in, the engine's register view
 * is synced from the legacy vs.graphics_ctrl/sequencer/cirrus state before
 * each trapped burst (gd54xx_sync_from_legacy — the "bridge").  P2 deletes
 * the bridge when the card layer owns register I/O.
 *
 * Renderer note: P1 only fixes the VRAM *representation*; the scanline
 * renderer is still the legacy packed/planar walk, so the on-screen image is
 * garbage until P2 ports svga_render.  P1 is verified by a VRAM digest A/B
 * against 86Box, not by a screenshot.
 *
 * Parts from 86Box vid_cl54xx.c, Copyright 2016-2020 Miran Grca, 2020 tonioni,
 * 2016-2020 TheCollector1995 (GPL-2.0-or-later).
 */

#include <stdlib.h>              /* getenv / strtoul — §vram-watch */
#include "tools/serial.h"        /* serial_printf — §vram-watch */
#include "guest/vga/cirrus_gd54xx.h"
#include "guest/vga/vga_device.h"   /* s3_streams_mode */
#include "guest/vga/vga_raster.h"   /* vga_raster_note_sa */
#include "guest/vga/vga_state.h"
#include "guest/vga/vga_trace.h"
#include "guest/pci/pci_emu.h"
#include "guest/mmio.h"
#include "tools/debug/debug_printf.h"
#include "vm.h"
#include <string.h>              /* memcmp — §cl-shadow */
#include "tools/pmm.h"            /* §cl-shadow */
#include "guest/smm.h"
#include "guest/cpu/x86/cpu_mode.h"

#define CIRRUS_SR7_BPP_SVGA  0x01

/* §cl-shadow (끝 절) — 처리기 갈고리가 쓰는 것 */
static volatile int g_sh_on;             /* 그림자가 A0000-AFFFF 에 사상돼 있다 */
static BOOLEAN g_sh_arm;                 /* 모양 · 엔진이 그림자를 허락한다 (classify 가 정함) — 덫 쓰기가 켜 본다 */
static UINT8  *g_sh_buf;
static void sh_try_on(UINT32 n);
static BOOLEAN sh_allowed(void);

UINT8 g_cirrus_chip_id = CIRRUS_ID_CLGD5446;
void cirrus_set_model(UINT8 chip_id) { g_cirrus_chip_id = chip_id; }
BOOLEAN cirrus_locked(void)
{
    return g_cirrus_chip_id < CIRRUS_ID_CLGD5429 && vs.cirrus.sr[0x06] != 0x12;
}
UINT8 cirrus_gre(void)
{
    return g_cirrus_chip_id >= CIRRUS_ID_CLGD5429 ? vs.cirrus.gr[0x0E] : 0;
}

/* P0 identity shim: the Cirrus card's PCI identity originates in this module.
 * vga_device_pci_init does the shared PCI programming and delegates the card-
 * specific vendor/device IDs here.  86Box CL-GD5446 = 0x1013 / 0x00b8. */
void cirrus_pci_init(pci_device_t *d)
{
    UINT8 *c = d->config;
    pci_cfg_write16(c, PCI_VENDOR_ID, 0x1013);   /* Cirrus Logic */
    pci_cfg_write16(c, PCI_DEVICE_ID, 0x00b8);   /* CL-GD5446    */
}

/* 86Box gd54xx_recalc_banking (vid_cl54xx.c:1719), folded to the GD5446 path.
 * On the 5446 gd54xx_is_5422() is always true and the chip-id sub-checks
 * (>=5426 && !=5424) hold, so the granularity reduces to GR0B bit5 (16K vs
 * 4K) selecting the shift for the GR09/GR0A bank offsets. */
void gd54xx_recalc_banking(gd54xx_t *gd)
{
    svga_core_t *svga = &gd->svga;
    UINT32 shift = (svga->gdcreg[0x0b] & CIRRUS_BANKING_GRANULARITY_16K) ? 14 : 12;

    svga->extra_banks[0] = (UINT32)svga->gdcreg[0x09] << shift;
    if (svga->gdcreg[0x0b] & CIRRUS_BANKING_DUAL)
        svga->extra_banks[1] = (UINT32)svga->gdcreg[0x0a] << shift;
    else
        svga->extra_banks[1] = svga->extra_banks[0] + 0x8000;
}

/* ------------------------------------------------------------------ *
 * Register-input bridge (temporary, until P2's gd54xx_out/in).       *
 *                                                                    *
 * Reconstructs the raw GC/SEQ register arrays and the derived write- *
 * engine mode fields that svga_write/read_common read, from the      *
 * decoded legacy state the guest programmed via vga_regs.c.  Runs    *
 * before each trapped A0000 burst; does NOT touch svga->latch (that  *
 * is engine-owned and must persist across read->write RMW cycles).   *
 * ------------------------------------------------------------------ */
static UINT8 s_gd54xx_sync_dirty = 1u;   /* ★쓰는 곳은 `gd54xx_mark_sync_dirty` 하나 */
static void gd54xx_sync_from_legacy(gd54xx_t *gd);

/* ══ §vga-fastwrite — 흔한 두 모양의 A0000 쓰기를 한 번 판정해 두고 곧장 VRAM 에 ══════════════════
 *
 * 원소 쓰기 한 번이 cirrus_mmio_write → gd54xx_write → svga_write(_linear) → svga_write_common 을 지나며
 * 매번 같은 레지스터를 다시 판정했다 (Doom2 timedemo vCPU 의 18 %, 한 번 ≈ 33 ns — 모드 X 기둥 그리기 2.9 억 회).
 * 판정의 입력은 전부 위 sync 의 출력이고 sync 는 입력이 바뀐 뒤 첫 접근에만 돌므로(§sync-dirty), 모양을 그
 * 끝에서 정하면 낡지 않는다.  모양의 조건은 svga_write_common 의 분기를 «그대로» 옮긴 것이다 (svga_core.c):
 *   공통  SR07 BPP_SVGA 끔(표준 VGA 경로) · adv_flags 에 ADDR_BY8/BY16/EXT_WRITE/LATCH8 없음(평면 4) ·
 *         쓰기 모드 0 · 회전 0 · 논리 연산 없음 · 비트마스크 FF · set/reset 끔 · translate_address 없음 ·
 *         VRAM 감시 꺼짐 — = 쓰기 모드 0 의 짧은 길 («값을 켜진 평면에 그대로»)
 *   M13   chain4 · packed_chain4/force_old_addr/fb_only 아님 → 평면 = 주소 하위 2 비트, 오프셋 (a&0xfffc)<<2 …
 *   MX    chain4 아님 · chain2 아님 → 평면 = 맵 마스크, 오프셋 a<<2
 * 주소 해석 두 갈래(맵 모드 1 = 뱅크 선형 · 그 밖 = decode)도 gd54xx_write 그대로다.
 * 노브 VGA_FASTWRITE: 1(기본) 켬 · 0 옛 경로 · 2 자가 검사(빠른 길의 결과를 옛 경로와 그 자리에서 대조). */
enum { FW_NONE = 0, FW_M13, FW_MX };
static UINT8 g_fw_shape;
static int   g_fw_mode = -1;
static UINT32 g_cl_fw_lo, g_cl_fw_hi;            /* 모양이 설 때 창이 해석하는 [lo, hi) (창 오프셋) — cirrus_decodes 의 그 표 */
static void gd54xx_fw_install(void);
static UINT8 gd54xx_fw_shape_of(const svga_core_t *svga);
/* §pacer §bus-split — 빠른 경로가 아니면 그래픽 컨트롤러 경로 값을 쓴다 (원래 86Box gd54xx_set_svga_fast 대로 바이트로 쪼갰다 —
 *   §cl-bus-real 로 실측 값이 됐다: vga_device.c vga_bus_timing_update).
 * ★원본 레지스터(vs.*)로 센다 — 엔진 동기화(gd54xx_sync_from_legacy)는 게으르게 «다음 A0000 창 접근» 에서 돌고, 패킹된
 *   SVGA 모드는 그리기가 전부 LFB 라 그 접근이 없다.  동기화 끝에서만 세던 때는 콜드 부팅의 텍스트 모드 값(쪼갬)이
 *   Win98 16 bpp 내내 남아 LFB 접근마다 86Box 의 두 배를 청구했다 (2026-10-31 Pandemonium: 바이트당 36 사이클 · 86Box 18).
 *   그래서 표지를 세우는 자리(gd54xx_mark_sync_dirty — 모든 VGA 포트 쓰기와 스냅샷 적재가 지난다)에서도 센다.
 *   vga_bus_timing_update 는 값이 같으면 바로 돌아간다. */
static void gd54xx_bus_split_update(void)
{
    /* §cl-bus-real — «빠름» = 체인-4 이고 그래픽 컨트롤러가 바이트를 안 만진다.  86Box 는 SR07 패킹까지 요구했지만 (VGA 13h 를
     *   느린 쪽으로) 실기 VGA 13h 쓰기 42.8 MB/s 는 패킹 쪽 값이다 (vga_device.c g_vga_bus_wr 머리말). */
    BOOLEAN fast = vs.graphics_ctrl.bitmask == 0xff && !vs.graphics_ctrl.raster_op &&
                   !vs.graphics_ctrl.enable_set_reset && vs.sequencer.chain_four;
    /* GD5428 (86Box 표 그대로 · 실측 없음): 86Box gd54xx_set_svga_fast 의 «packed_chain4» — SR07 패킹 모드도 요구. */
    if (cirrus_chip_id() < CIRRUS_ID_CLGD5446 && !(vs.cirrus.sr[0x07] & CIRRUS_SR7_BPP_SVGA))
        fast = FALSE;
    vga_bus_timing_update((BOOLEAN)!fast);
}
/* sync 끝마다 — 모양을 정하고 «언제나» 설치까지 한다 (모양이 NONE 으로 떨어질 때도 일반 콜백으로 되돌려야 한다). */
static void gd54xx_fw_classify(svga_core_t *svga)
{
    g_fw_shape = gd54xx_fw_shape_of(svga);
    gd54xx_fw_install();
    gd54xx_bus_split_update();
    g_sh_arm = (g_fw_shape == FW_M13) && sh_allowed();   /* §cl-shadow */
}
static UINT8 gd54xx_fw_shape_of(const svga_core_t *svga)
{
    if (g_fw_mode < 0) {
        const char *e = getenv("VGA_FASTWRITE");
        g_fw_mode = (e && *e) ? (int)strtol(e, (char **)0, 10) : 1;
    }
    if (!g_fw_mode || svga->translate_address || g_vram_watch_on) return FW_NONE;
    /* ★The display-memory gates are part of the SHAPE, not a per-byte test.  They
     *   change only through a register write — PCI04 b1 (vga_pci_write_cb), MISC b1,
     *   GRE[4], SR4 b1/b3 (vga_io_write) — and every one of those marks sync dirty,
     *   so they are re-judged here before the next access.  A shape the gates could
     *   refuse falls to the general path, which still tests each access.  As a
     *   per-byte call (`vga_dispmem_on()` across files, PCI04 read, MISC, GRE) it
     *   cost Doom2 7 % on Cirrus — ~15 M fast-path bytes a second (2026-10-10). */
    if (!vga_dispmem_on()) return FW_NONE;
    if (!vs.sequencer.extended_mem && !vs.sequencer.chain_four) return FW_NONE;   /* SR4 b1 = 0: 64 K limit (gd54xx_extmem_drops) */
    if (svga->seqregs[0x07] & CIRRUS_SR7_BPP_SVGA) return FW_NONE;
    if (svga->adv_flags & (SVGA_FLAG_ADDR_BY8 | SVGA_FLAG_ADDR_BY16 | SVGA_FLAG_EXT_WRITE | SVGA_FLAG_LATCH8)) return FW_NONE;
    if (svga->writemode != 0 || (svga->gdcreg[3] & 0x1f) || svga->gdcreg[8] != 0xff) return FW_NONE;
    if (svga->gdcreg[1] && !svga->set_reset_disabled) return FW_NONE;
    if (svga->chain4)
        return (!svga->packed_chain4 && !svga->force_old_addr && !svga->fb_only) ? FW_M13 : FW_NONE;
    return !svga->chain2_write ? FW_MX : FW_NONE;
}
/* SR4 b1 = 0 — «the effective memory size is 64K» (TRM 5359-5361): 16 KB of
 * each plane, 32 KB odd/even; chain-4 and packed SVGA need the whole array.
 * `off` is the window offset.  vgastd sr4_b1_* (vga_mem.c / svga_core.c carry
 * the same rule for the other paths). */
static inline BOOLEAN gd54xx_extmem_drops(UINT32 off)
{
    return !vs.sequencer.extended_mem && !vs.sequencer.chain_four &&
           !(vs.cirrus.sr[0x07] & CIRRUS_SR7_BPP_SVGA) &&
           (off & 0xFFFFu) >= (vs.sequencer.odd_even ? 0x4000u : 0x8000u);
}

/* 한 바이트 — 호출자가 창 해석(cirrus_decodes)·구멍·BLT 창을 이미 걸렀다.  `off` = 창 오프셋 (gpa − A0000). */
static inline void gd54xx_fw_store(svga_core_t *s, UINT32 off, UINT8 val)
{
    UINT32 a;   /* display-memory gates: judged in the shape (gd54xx_fw_shape_of) */
    BOOLEAN linear = FALSE;
    UINT8  wm;
    if (((s->gdcreg[6] >> 2) & 3) == 1) {                     /* gd54xx_write 의 뱅크 선형 갈래 */
        a = off & s->banked_mask;
        a = (a & 0x7fff) + s->extra_banks[(a >> 15) & 1];
        linear = TRUE;
    } else {
        a = svga_decode_addr(s, off, TRUE);
        if (a == 0xffffffff) return;
    }
    if (g_fw_shape == FW_M13) {
        wm = (UINT8)(1u << (a & 3));
        if (!linear) a &= ~3u;
        a = ((a & 0xfffc) << 2) | ((a & 0x30000) >> 14) | (a & ~0x3ffffu);
    } else {
        wm = (UINT8)s->writemask;
        a <<= 2;
    }
    a &= s->decode_mask;
    if (a >= s->vram_max) return;
    a &= s->vram_mask;
    if (wm & 1) s->vram[a]     = val;
    if (wm & 2) s->vram[a | 1] = val;
    if (wm & 4) s->vram[a | 2] = val;
    if (wm & 8) s->vram[a | 3] = val;
}
/* 자가 검사(VGA_FASTWRITE=2): 빠른 길이 쓸 네 바이트 묶음을 옛 경로로도 써 보고 대조한다 — 옛 경로가 «다른
 * 자리» 에 쓰는 결함은 이 대조로 못 본다 (그쪽은 vgafuzz 의 노브 대조가 문다). */
static UINT64 g_fw_checked, g_fw_mism;
static void gd54xx_fw_store_checked(svga_core_t *s, UINT32 off, UINT8 val)
{
    UINT32 a = off;
    if (((s->gdcreg[6] >> 2) & 3) == 1) { a = off & s->banked_mask; a = (a & 0x7fff) + s->extra_banks[(a >> 15) & 1]; }
    else if ((a = svga_decode_addr(s, off, TRUE)) == 0xffffffff) { gd54xx_write(&vs.gd54xx, off, val); return; }
    a = (g_fw_shape == FW_M13) ? (((a & 0xfffc) << 2) | ((a & 0x30000) >> 14) | (a & ~0x3ffffu)) : (a << 2);
    a = (a & s->decode_mask) & ~3u;
    if (a >= s->vram_max) { gd54xx_write(&vs.gd54xx, off, val); return; }
    a &= s->vram_mask;
    UINT8 before[4], fast[4];
    for (int i = 0; i < 4; i++) before[i] = s->vram[a | i];
    gd54xx_fw_store(s, off, val);
    for (int i = 0; i < 4; i++) { fast[i] = s->vram[a | i]; s->vram[a | i] = before[i]; }
    gd54xx_write(&vs.gd54xx, off, val);
    g_fw_checked++;
    for (int i = 0; i < 4; i++)
        if (fast[i] != s->vram[a | i]) {
            if (g_fw_mism++ < 16)
                serial_printf("[vga-fastwrite] ★불일치 shape=%d off=%x val=%02x vram=%x plane=%d fast=%02x ref=%02x\n",
                              (UINT64)g_fw_shape, (UINT64)off, (UINT64)val, (UINT64)a, (UINT64)i,
                              (UINT64)fast[i], (UINT64)s->vram[a | i]);
            break;
        }
    if ((g_fw_checked & 0xFFFFFu) == 0)
        serial_printf("[vga-fastwrite] 자가 검사 %d 바이트 · 불일치 %d\n", (UINT64)g_fw_checked, (UINT64)g_fw_mism);
}
static inline void gd54xx_fw_put(UINT32 off, UINT8 val)
{
    if (__builtin_expect(g_fw_mode == 2, 0)) gd54xx_fw_store_checked(&vs.gd54xx.svga, off, val);
    else                                      gd54xx_fw_store(&vs.gd54xx.svga, off, val);
}
static inline void gd54xx_sync_if_dirty(void)
{
    if (s_gd54xx_sync_dirty) { s_gd54xx_sync_dirty = 0u; gd54xx_sync_from_legacy(&vs.gd54xx); }
}
static void gd54xx_sync_from_legacy(gd54xx_t *gd)
{
    svga_core_t *svga = &gd->svga;

    /* Static geometry — idempotent; also re-establishes the vram alias after a
     * snapshot load nulled the pointer. */
    svga->vram        = vs.memory;
    svga->vram_mask   = vs.memsize - 1;
    svga->vram_max    = vs.memsize;
    svga->decode_mask = vs.memsize - 1;
    svga->crtc[0x27]  = cirrus_chip_id();
    svga->priv        = gd;

    /* Standard Graphics Controller GR00-08: reconstruct the raw bytes the
     * engine indexes from our decoded vs.graphics_ctrl fields. */
    svga->gdcreg[0] = vs.graphics_ctrl.set_reset;
    svga->gdcreg[1] = vs.graphics_ctrl.enable_set_reset;
    svga->gdcreg[2] = vs.graphics_ctrl.color_compare;
    svga->gdcreg[3] = vs.graphics_ctrl.data_rotate | (vs.graphics_ctrl.raster_op << 3);
    svga->gdcreg[4] = vs.graphics_ctrl.read_map_select;
    svga->gdcreg[6] = vs.graphics_ctrl.graphics_alpha
                    | (vs.graphics_ctrl.chain_odd_even << 1)
                    | (vs.graphics_ctrl.memory_mapping << 2);
    svga->gdcreg[7] = vs.graphics_ctrl.color_dont_care;
    svga->gdcreg[8] = vs.graphics_ctrl.bitmask;

    /* Cirrus extended GR09-3F (stored raw, absolute-indexed, in vs.cirrus.gr). */
    for (int i = 0x09; i < 0x40; i++)
        svga->gdcreg[i] = vs.cirrus.gr[i];

    /* Sequencer: SR02 full 8-bit (ADDR_BY8 write-mask), SR07/SR17 raw. */
    svga->seqregs[2]    = vs.sequencer.seq2_raw;
    svga->seqregs[7]    = vs.cirrus.sr[0x07];
    svga->seqregs[0x17] = vs.cirrus.sr[0x17];

    /* Derived write/read-engine mode (86Box svga_out derivations). */
    svga->writemask    = vs.sequencer.map_mask;
    svga->writemode    = vs.graphics_ctrl.write_mode;       /* 0-3; EXT_WRITE 4/5 later */
    svga->readmode     = vs.graphics_ctrl.read_mode ? 1 : 0;
    svga->readplane    = vs.graphics_ctrl.read_map_select & 3;
    svga->chain4       = vs.sequencer.chain_four ? 8 : 0;
    svga->chain2_write = vs.sequencer.odd_even ? 0 : 1;      /* SR04 bit2 clear => chain2 */
    svga->chain2_read  = vs.graphics_ctrl.odd_even ? 1 : 0;  /* GR05 bit4 */

    /* Cirrus SR07 / GR0B derived flags (86Box vid_cl54xx.c SR07:850, GR0B:992). */
    svga->packed_chain4      = (vs.cirrus.sr[0x07] & CIRRUS_SR7_BPP_SVGA) ? 1 : 0;
    svga->set_reset_disabled = (cirrus_has_mmio() && (vs.cirrus.sr[0x07] & CIRRUS_SR7_BPP_SVGA)) ? 1 : 0;   /* 86Box: 5429+ */
    {
        UINT8 gr0b = vs.cirrus.gr[0x0b];
        UINT8 f = 0;
        if (gr0b & 0x01) f  = SVGA_FLAG_EXTRA_BANKS;
        if (gr0b & 0x02) f |= SVGA_FLAG_ADDR_BY8;
        if (gr0b & 0x04) f |= SVGA_FLAG_EXT_WRITE;
        if (gr0b & 0x08) f |= SVGA_FLAG_LATCH8;
        if ((gr0b & 0x10) && (f & SVGA_FLAG_EXT_WRITE))
            f |= SVGA_FLAG_ADDR_BY16;
        svga->adv_flags = f;
    }
    svga->force_old_addr = 0;
    svga->fb_only        = 0;

    /* Banking: extra_banks from GR09/0A/0B; banked_mask from the GR06 window;
     * write/read_bank stay 0 (Cirrus banks via extra_banks, and the 128K
     * planar window needs no generic bank). */
    gd54xx_recalc_banking(gd);
    svga->write_bank  = 0;
    svga->read_bank   = 0;
    svga->banked_mask = (vs.graphics_ctrl.memory_mapping <= 1) ? 0xffff : 0x7fff;
    gd54xx_fw_classify(svga);
}

/* 86Box gd54xx_write (vid_cl54xx.c:2330): the SR07/GR06 gate.  When SVGA
 * extended mode is off and the window is not the 64K A0000 (mmap!=1), the
 * access is standard planar VGA and goes through svga_write (non-linear,
 * decode_addr).  Otherwise it is the SVGA banked-linear path: fold in the
 * dual bank, then svga_write_linear.  (The BLT system-source write path and
 * write-modes 4/5 land in P4.) */
/* §vram-watch — "which path wrote THIS VRAM byte?".  Up to two env-set windows
 * (VRAM_WATCH=<hex VRAM offset>[,<hex offset>]); every instrumented write
 * path names itself when it lands inside one.  Built for the case where a picture
 * appears at the WRONG VRAM offset and the trace of blit commands is identical to
 * the oracle's — then the question is no longer "which command" but "which write
 * path", and nothing else answers it.  Silence is an answer too: it means the
 * write reached VRAM through the EPT-direct aperture, i.e. the GUEST picked the
 * address. */
UINT32 g_vram_watch, g_vram_watch2;
BOOLEAN g_vram_watch_on;                  /* hot-path gate — see the header */

/* Parse the two windows ONCE, at VGA init, so g_vram_watch_on is trustworthy
 * before the first blit.  Lazy init inside vram_watch_hit cannot serve an inline
 * caller that skips the call when the flag is clear (the flag would never be
 * set), so the parse has to be eager. */
void vram_watch_init(void)
{
    const char *a = getenv("VRAM_WATCH");
    char *end = (char *)0;
    g_vram_watch  = (a && *a) ? (UINT32)strtoul(a, &end, 16) : 0xFFFFFFFFu;
    g_vram_watch2 = (end && *end == ',' && end[1]) ? (UINT32)strtoul(end + 1, (char **)0, 16)
                                                  : 0xFFFFFFFFu;
    g_vram_watch_on = (g_vram_watch != 0xFFFFFFFFu) || (g_vram_watch2 != 0xFFFFFFFFu);
}

BOOLEAN vram_watch_hit(UINT32 off)
{
    static int init;
    if (!init) { init = 1; vram_watch_init(); }
    /* Page-granular, and SYMMETRIC.  A one-sided [watch, watch+N) window misses
     * the write that starts just BELOW the address of interest — and a Cirrus
     * write-mode-4/5 store covers 8 or 16 pixels from its base, so the byte you
     * are hunting is routinely written by a store whose own address is lower.
     * Measured: a watch anchored exactly on the first missing pixel logged
     * nothing at all, which reads as "nobody wrote it". */
    return (g_vram_watch  != 0xFFFFFFFFu && (off & ~0xFFFu) == (g_vram_watch  & ~0xFFFu))
        || (g_vram_watch2 != 0xFFFFFFFFu && (off & ~0xFFFu) == (g_vram_watch2 & ~0xFFFu));
}

BOOLEAN cirrus_memsys_take_window_byte(UINT8 val);   /* vbe.c §cl-sys-a0000 */

void gd54xx_write(gd54xx_t *gd, UINT32 addr, UINT8 val)
{
    svga_core_t *svga = &gd->svga;

    if (cirrus_memsys_take_window_byte(val)) return;
    if (cirrus_gre() & 0x18) return;        /* GRE[4] host access disabled · GRE[3] writes invalid */
    if (gd54xx_extmem_drops(addr)) return;        /* SR4 b1 */
    if (!vga_dispmem_on()) return;                /* PCI04 b1 · MISC b1 */

    if (!(svga->seqregs[0x07] & CIRRUS_SR7_BPP_SVGA) &&
        (((svga->gdcreg[6] >> 2) & 0x03) != 0x01)) {
        svga_write(svga, addr, val);
        return;
    }

    UINT32 win = addr;
    addr &= svga->banked_mask;
    addr = (addr & 0x7fff) + svga->extra_banks[(addr >> 15) & 1];
    if (vram_watch_hit(addr))
        serial_printf("[vramw] banked win=%x -> vram=%x val=%02x bank0=%x bank1=%x mask=%x\n",
                      (UINT64)win, (UINT64)addr, (UINT64)val,
                      (UINT64)svga->extra_banks[0], (UINT64)svga->extra_banks[1],
                      (UINT64)svga->banked_mask);
    svga_write_linear(svga, addr, val);
}

/* §read-ring — "what did the guest READ just before it branched?".
 *
 * A guest that skips a drawing call read something first, and the read stream is
 * far too loud to print whole.  So keep the last N reads in a ring and dump it at
 * a LANDMARK present on BOTH axes (a GR0B <- 0x2e write), which makes the two
 * dumps comparable even though the runs are not time-aligned.  0x3DA/0x3BA are
 * folded out: their value IS the clock, so they differ by construction.
 * Armed by the same VRAM_WATCH gate as §vram-watch (osa 86Box: OSA_VRAMW). */
#define OSA_RD_N 8192
static struct { char k; UINT32 a; UINT32 v; } g_rd[OSA_RD_N];
static UINT32 g_rd_head;

void osa_rd_push(char k, UINT32 a, UINT32 v)
{
    (void)vram_watch_hit(0);          /* forces the env parse on the first call */
    if (g_vram_watch == 0xFFFFFFFFu) return;   /* not armed */
    g_rd[g_rd_head % OSA_RD_N].k = k;
    g_rd[g_rd_head % OSA_RD_N].a = a;
    g_rd[g_rd_head % OSA_RD_N].v = v;
    g_rd_head++;
}

void osa_rd_dump(const char *why)
{
    if (g_vram_watch == 0xFFFFFFFFu) return;
    UINT32 n = (g_rd_head < OSA_RD_N) ? g_rd_head : OSA_RD_N;
    serial_printf("[RDDUMP] %a — last %d reads (oldest first)\n", why, (UINT64)n);
    for (UINT32 i = 0; i < n; i++) {
        UINT32 idx = (g_rd_head - n + i) % OSA_RD_N;
        serial_printf("[RD] %c %05x=%02x\n", (UINT64)g_rd[idx].k,
                      (UINT64)g_rd[idx].a, (UINT64)g_rd[idx].v);
    }
}

UINT8 gd54xx_read(gd54xx_t *gd, UINT32 addr)
{
    svga_core_t *svga = &gd->svga;

    if (gd54xx_extmem_drops(addr)) return 0xFF;   /* SR4 b1 */
    /* PCI04 b1 off, or GRE[4] «host access to the display memory is disabled»
     * (TRM 11819-11821) / GRE[3] «memory reads … are not valid» (11853-11856):
     * the read does not return memory (cl46res gre_b4_read_off · pci04_b1_rd).
     * The value is unstated. */
    if (!vga_dispmem_on() || (cirrus_gre() & 0x18)) return 0xFF;

    if (!(svga->seqregs[0x07] & CIRRUS_SR7_BPP_SVGA) &&
        (((svga->gdcreg[6] >> 2) & 0x03) != 0x01))
        return svga_read(svga, addr);

    addr &= svga->banked_mask;
    addr = (addr & 0x7fff) + svga->extra_banks[(addr >> 15) & 1];
    {
        UINT8 rv = svga_read_linear(svga, addr);
        osa_rd_push('w', addr & svga->vram_mask, rv);
        return rv;
    }
}

/* ------------------------------------------------------------------ *
 * A0000 full-trap MMIO handlers + mapping.                           *
 * ------------------------------------------------------------------ */

/* Does the card decode this address AT ALL right now?
 *
 * 86Box expresses the GR06[3:2] window by MAPPING only that range
 * (gd543x_recalc_mapping: 128K at A0000 / 64K at A0000 / 32K at B0000 / 32K at
 * B8000); everything else in A0000-BFFFF is simply not the card's, so a read
 * gets 0xFF off an undriven bus and a write goes nowhere.  We trap all 128K
 * instead — one static region, no re-map dance — and the standing justification
 * was that svga_decode_addr rejects out-of-window offsets internally.
 *
 * That is only true of ONE of the two branches below.  gd54xx_read/write send
 * the map==1 case down the BANKED path (svga_read_linear / svga_write_linear),
 * which never calls svga_decode_addr — so with the 64K window selected, an
 * access at 0xB8000 folded into bank 1 and hit VRAM that the card does not
 * decode.  Measured: b8probe step 10 read 0x00 out of the text page where the
 * oracle read 0xFF, and the write side would have been worse (silent VRAM
 * corruption at an address the guest believes is dead).  So the window check
 * belongs here, at the trap, where it applies to both branches. */
static BOOLEAN cirrus_decodes(UINT32 w)
{
    switch (vs.graphics_ctrl.memory_mapping & 3) {
    case 0:  return w < 0x20000;                  /* 128K at A0000 */
    case 1:  return w < 0x10000;                  /*  64K at A0000 */
    case 2:  return w >= 0x10000 && w < 0x18000;  /*  32K at B0000 */
    default: return w >= 0x18000 && w < 0x20000;  /*  32K at B8000 */
    }
}

/* §linear-aperture — is the legacy A0000 window DEAD right now?
 *
 * 86Box gd543x_recalc_mapping (vid_cl54xx.c:1748) forks on three terms:
 *
 *     if (!is_5422 || !(seqregs[0x07] & 0xf0) || !(seqregs[0x07] & BPP_SVGA))
 *         ... map the legacy A0000/B0000 banked window (GR06[3:2])
 *     else
 *         mem_mapping_disable(&svga->mapping);   <-- the window is not decoded
 *         ... map the linear aperture instead
 *
 * SR07's UPPER nibble is the fork, and we had no reader for it anywhere — only
 * bit0 — so we mapped the banked window unconditionally and quietly ate writes
 * the card does not decode into VRAM.  is_5422 is `crtc[0x27] >= CLGD5422` and
 * we only ever are a CL-GD5446 (cirrus_init sets 0x27 = CIRRUS_ID_CLGD5446), so
 * that term is constant TRUE here; the aperture BASE the else-branch computes is
 * the PCI lfb_base for a PCI 5446, which vbe.c already maps — the only thing
 * missing was killing the legacy window.
 *
 * Measured (vgamset rows 14/15/16, 24bpp 800x600 / 640x480): every register
 * agreed on both axes, and reading the window gave 86Box 0xFF (nobody decodes
 * it) against our 0x00 (VRAM).  The Win3.1 gd5446 24bpp driver sets SR07=0x15
 * at 800x600/640x480 and 0x05 at 1024x768 — exactly the two resolutions that
 * tore and the one that did not. */
BOOLEAN cirrus_linear_aperture(void)
{
    if (!vs.cirrus.active) return FALSE;
    return (vs.cirrus.sr[0x07] & 0xf0) != 0
        && (vs.cirrus.sr[0x07] & CIRRUS_SR7_BPP_SVGA) != 0;
}

/* Installed state for the above, read by the trap handlers.  Same §layout-SSOT
 * rule as g_cirrus_engine_mapped: the handlers must dispatch on what is
 * INSTALLED, not on a freshly-evaluated predicate, or a write taken before the
 * re-map lands is served by the wrong arm. */
static BOOLEAN g_cirrus_hole_mapped;

/* mmio callbacks receive the window offset `w` = gpa − 0xA0000 (the A/B windows register with that
 * internal base) — the offset within the 0xA0000-0xBFFFF window the engine wants (86Box
 * svga_decode_addr masks &0x1ffff). */
JIT_ABI static void cirrus_mmio_write(void *ctx, UINT32 w, UINT32 value, UINT32 size)
{
    /* §one-representation, the B-window half: this region and the BitBLT window
     * both cover 0xB8000, and mmio_dispatch serves whichever sits in the LOWER
     * slot.  Rather than depend on registration order — the §layout-SSOT trap —
     * forward the page explicitly whenever the BLT owns it.  Then it does not
     * matter which region the dispatch picked. */
    if (cirrus_mmio_owns_b8000() && w >= 0x18000 && w < 0x1C000) {   /* B8000-BBFFF alias */
        cirrus_blt_mmio_write(ctx, w, value, size);
        return;
    }
    /* §cl-bc000 (vbe.c) — the same forwarding for the GR31[6] system-source
     * aperture at BC000-BFFFF, while a colour-expand stream waits for it. */
    {   extern BOOLEAN cirrus_memsys_alt_take(UINT32 w, UINT32 value, UINT32 size);
        if (w >= 0x1C000 && w < 0x20000 && cirrus_memsys_alt_take(w, value, size)) return; }

    /* Linear-aperture mode: this window is not decoded, the write goes nowhere.
     *
     * §silent-drop: this IS the intended behaviour of an undecoded window, but a
     * guest that writes here anyway loses pixels with no trace at all, which is
     * indistinguishable from "the guest never drew that".  Count it and say so
     * once per burst under GEOM so the ambiguity is never paid for twice. */
    if (__builtin_expect(g_sh_on, 0) && w + size <= 0x10000u) {   /* §cl-shadow — 늦게 온 접근 (링 · JIT) 도 그림자로: 한 벌 */
        for (UINT32 i = 0; i < size; i++) g_sh_buf[w + i] = (UINT8)(value >> (i * 8));
        return;
    }
    if (g_cirrus_hole_mapped) {
        static UINT32 dropped;
        if (++dropped == 1 || (dropped & 0xFFF) == 0)
            debug_printf(DBG_CLS_GEOM, "[clhole] DROP A0000-window write addr=%x size=%d "
                         "(linear aperture owns the card) n=%d\n",
                         (UINT64)(0xA0000u + w), (UINT64)size, (UINT64)dropped);
        return;
    }

    /* Recorder: this is the THIRD write path into VRAM.  When the engine owns
     * the aperture (16-colour planar) the guest's writes land here, not in
     * vga_mem_write and not on the JIT funnel — a Cosmo trace showed 37k GR05
     * and 34k SR02 register writes with no VRAM classes at all until this hook
     * existed. */
    if (g_vgatr_on) vgatr_vramw(0xA0000u + w, size);

    gd54xx_sync_if_dirty();
    /* Decoded per byte, not once per access: a burst that straddles the window
     * edge has its far half outside, and that half is not the card's. */
    if (g_fw_shape != FW_NONE) {                                 /* §vga-fastwrite */
        for (UINT32 i = 0; i < size; i++)
            if (cirrus_decodes(w + i)) gd54xx_fw_put(w + i, (UINT8)(value >> (i * 8)));
        if (__builtin_expect(g_sh_arm, 0)) sh_try_on(size);          /* §cl-shadow */
        return;
    }
    for (UINT32 i = 0; i < size; i++) {
        if (!cirrus_decodes(w + i)) continue;
        gd54xx_write(&vs.gd54xx, w + i, (UINT8)(value >> (i * 8)));
    }
}

/* §mmio-bulk (mmio.h) — a string run into the aperture, one lookup for the
 * whole run.  Exactly the element path's meaning: per byte, decode + the
 * card's write pipeline; the legacy-register sync once per run instead of
 * once per byte.  Refused (nothing written) whenever the element path would
 * take a different branch for some byte of the run: the BitBLT window, the
 * linear-aperture hole, or a byte the card does not decode. */
static BOOLEAN cirrus_mmio_write_bulk(void *ctx, UINT32 w, const UINT8 *src, UINT32 len, UINT32 esz)
{
    (void)esz;
    if (__builtin_expect(g_sh_on, 0) && w + len <= 0x10000u) { memcpy(g_sh_buf + w, src, len); return TRUE; }   /* §cl-shadow */
    if (g_cirrus_hole_mapped) return FALSE;
    if (cirrus_mmio_owns_b8000() && w < 0x19000 && w + len > 0x18000) return FALSE;
    {   extern BOOLEAN cirrus_memsys_alt_take(UINT32 w, UINT32 value, UINT32 size);
        if (w + len > 0x1C000 && cirrus_memsys_alt_take(0, 0, 0)) return FALSE; }   /* §cl-bc000 armed */
    for (UINT32 i = 0; i < len; i++)
        if (!cirrus_decodes(w + i)) return FALSE;
    if (g_vgatr_on) vgatr_vramw(0xA0000u + w, len);
    gd54xx_sync_if_dirty();
    if (g_fw_shape != FW_NONE) {                                 /* §vga-fastwrite */
        for (UINT32 i = 0; i < len; i++)
            gd54xx_fw_put(w + i, src[i]);
        if (__builtin_expect(g_sh_arm, 0)) sh_try_on(len);          /* §cl-shadow */
    } else {
        for (UINT32 i = 0; i < len; i++)
            gd54xx_write(&vs.gd54xx, w + i, src[i]);
    }
    return TRUE;
}

/* §vga-fastwrite 의 «설치» 절반 — 모양이 서 있는 동안 A0000 영역의 원소 쓰기 콜백을 이것으로 갈아 끼운다 (DOSBox 가
 * 모드마다 VGA 페이지 핸들러를 바꾸는 자리).  일반 길의 판정 사슬(BLT 창·구멍·트레이서·sync·바이트별 창 해석)을
 * 매 쓰기마다 다시 걷지 않고 «한계 비교 하나» 로 줄인다.  그 사슬의 각 항이 여기서 어디로 갔나:
 *   · BLT 창(owns_b8000) — SR07 BPP_SVGA 가 전제인데 그건 모양 NONE 이다.  SR07 을 바꾸는 쓰기는 포트 깔때기라
 *     sync_dirty 를 세운다 → 아래 첫 줄이 일반 길로 보내고, 그 sync 가 모양을 다시 정하며 설치도 다시 한다.
 *   · 구멍·트레이서 — 레지스터 밖에서도 바뀌니 런타임에 본다 (전역 둘, 한 비교).
 *   · 창 해석 — 설치 때 [g_cl_fw_lo, g_cl_fw_hi) 로 굳혔다 (GR06 역시 포트 깔때기 → sync_dirty).
 * 조건 하나라도 어긋나면 그 쓰기 전체를 일반 길(cirrus_mmio_write)로 넘긴다 — 뜻은 거기 한 벌이다. */
JIT_ABI static void cirrus_mmio_write_fast(void *ctx, UINT32 w, UINT32 value, UINT32 size)
{
    if (__builtin_expect(s_gd54xx_sync_dirty || g_vgatr_on || g_cirrus_hole_mapped || g_sh_on, 0)
        || w < g_cl_fw_lo || w + size > g_cl_fw_hi) {
        cirrus_mmio_write(ctx, w, value, size);
        return;
    }
    for (UINT32 i = 0; i < size; i++) gd54xx_fw_put(w + i, (UINT8)(value >> (i * 8)));
    if (__builtin_expect(g_sh_arm, 0)) sh_try_on(size);              /* §cl-shadow */
}

static int g_cirrus_mmio_handle = -1;
/* «엔진 상태가 낡았다» 는 표지를 세우는 유일한 자리 — 다음 접근이 동기화한다 (`gd54xx_sync_if_dirty`). */
void gd54xx_mark_sync_dirty(void)
{
    s_gd54xx_sync_dirty = 1u;
    if (vs.cirrus.active) gd54xx_bus_split_update();   /* §bus-split */
}
/* sync 끝(classify)마다 부른다 — 모양에 맞는 원소 쓰기 콜백을 영역에 단다.  등록이 새로 서면(mmio_register 는
 * 일반 콜백으로 등록한다) 다음 sync 까지 일반 길이 서비스한다: 느릴 뿐 뜻은 같다. */
static void gd54xx_fw_install(void)
{
    if (g_fw_shape != FW_NONE) {
        switch (vs.graphics_ctrl.memory_mapping & 3) {
        case 0:  g_cl_fw_lo = 0x00000; g_cl_fw_hi = 0x20000; break;
        case 1:  g_cl_fw_lo = 0x00000; g_cl_fw_hi = 0x10000; break;
        case 2:  g_cl_fw_lo = 0x10000; g_cl_fw_hi = 0x18000; break;
        default: g_cl_fw_lo = 0x18000; g_cl_fw_hi = 0x20000; break;
        }
    }
    if (g_cirrus_mmio_handle >= 0) {
        mmio_set_write(g_cirrus_mmio_handle,
                       g_fw_shape != FW_NONE ? cirrus_mmio_write_fast : cirrus_mmio_write);
    }
}

JIT_ABI static UINT32 cirrus_mmio_read(void *ctx, UINT32 w, UINT32 size)
{
    if (cirrus_mmio_owns_b8000() && w >= 0x18000 && w < 0x1C000)   /* B8000-BBFFF alias */
        return cirrus_blt_mmio_read(ctx, w, size);

    UINT32 v = 0;
    if (__builtin_expect(g_sh_on, 0) && w + size <= 0x10000u) {   /* §cl-shadow */
        for (UINT32 i = 0; i < size; i++) v |= (UINT32)g_sh_buf[w + i] << (i * 8);
        return v;
    }
    if (g_cirrus_hole_mapped) {                  /* undriven bus, all ones */
        for (UINT32 i = 0; i < size; i++) v |= 0xFFu << (i * 8);
        return v;
    }
    gd54xx_sync_if_dirty();
    for (UINT32 i = 0; i < size; i++) {
        UINT8 b = cirrus_decodes(w + i)
                ? gd54xx_read(&vs.gd54xx, w + i)
                : 0xFF;              /* undriven bus, as 86Box's unmapped range */
        v |= (UINT32)b << (i * 8);
    }
    return v;
}

static UINT32 g_cirrus_mmio_len;             /* bytes the live registration covers */
int cirrus_mmio_slot(void) { return mmio_handle_slot(g_cirrus_mmio_handle); }

static void cirrus_mmio_release(void)
{
    if (g_cirrus_mmio_handle >= 0) {
        mmio_unregister(g_cirrus_mmio_handle);
        g_cirrus_mmio_handle = -1;
        g_cirrus_mmio_len = 0;
    }
}

/* Take 0xA0000..+len as a full trap: register the region (re-registering if the
 * length changed) and clear R+W+X on every page it covers so all guest accesses
 * funnel through the callbacks above.  Two lengths exist — the interleaved
 * engine takes all 128K, the linear-aperture hole takes only the 64K legacy
 * window (see its call site for why it stops there). */
static void cirrus_mmio_claim(UINT32 len)
{
    if (g_cirrus_mmio_handle >= 0 && g_cirrus_mmio_len != len)
        cirrus_mmio_release();

    if (g_cirrus_mmio_handle < 0) {
        g_cirrus_mmio_handle = mmio_register(0xA0000, len, 0x00000, &vs,
                                             cirrus_mmio_read, cirrus_mmio_write);
        mmio_set_write_bulk(g_cirrus_mmio_handle, cirrus_mmio_write_bulk);
        g_cirrus_mmio_len = len;
    }

    for (UINT32 i = 0; i < len / GUEST_PAGE_SIZE; i++)
        vm_set_page_perm(vcpu, 0xA0000 + i * GUEST_PAGE_SIZE, FALSE, FALSE, FALSE);
}

/* §one-representation, the WINDOW half — 0xB0000-0xBFFFF is a DECODE, never an
 * alias, and on this card it is trapped for the WHOLE life of the device.
 *
 * What it replaces.  vga_update_legacy_window() used to hand those sixteen pages
 * to the guest EPT-direct at `vs.memory + (gpa - 0xA0000)` whenever the
 * interleaved engine was not mapped — i.e. 0xB8000 became a second name for VRAM
 * offset 0x18000.  The card has no such name: every path that reaches VRAM
 * through the window subtracts the WINDOW base (svga_decode_addr for the planar
 * engine, `addr & banked_mask` + extra_banks for the packed one), so text
 * written at 0xB8000 belongs near VRAM 0, chain-2 interleaved.  Two names for
 * one buffer is exactly the dual representation this section is closing.
 *
 * Measured (vgafuzz F81, packed SVGA + chain-4): our frame carried two extra
 * scanlines the oracle did not have, and reversing the address arithmetic put
 * every one of those pixels in 0x1803E..0x18088 — the legacy alias of the text
 * page, sitting in the middle of the address space the scan-out walks.  Nine of
 * the twenty remaining mismatches were that alias.
 *
 * The cost is a VMEXIT per byte of 0xB0000-0xBFFFF traffic.  That is not a new
 * class: the same pages were already trapped for every mode where the engine
 * owns the aperture, which is all of text, planar and standard 256-colour.  What
 * changes is that the packed/identity modes stop being an exception — and those
 * are precisely the modes in which no guest writes text. */
static int g_cirrus_bwin_handle = -1;

static void cirrus_claim_bwindow(void)
{
    if (g_cirrus_bwin_handle < 0)
        g_cirrus_bwin_handle = mmio_register(0xB0000, 0x10000, 0x10000, &vs,
                                             cirrus_mmio_read, cirrus_mmio_write);
    for (UINT32 i = 0; i < 16; i++)
        vm_set_page_perm(vcpu, 0xB0000 + i * GUEST_PAGE_SIZE, FALSE, FALSE, FALSE);
}

/* Card-ops mem_ept slot (returns "did the engine take ownership?").
 *
 * The interleaved engine owns the aperture ONLY for **planar** VGA graphics
 * (graphics_alpha, chain-4 off, SR07-packed off) — i.e. the 4bpp EGA/VGA
 * modes like the 640x480x16 Windows desktop, which is the half-fill target and
 * the one representation that genuinely needs the plane-interleaved store.
 *
 * Chain-4 (mode 13h) and Cirrus packed/hi-colour SVGA modes are LINEAR: they
 * worked correctly on the legacy EPT-direct aperture and don't need the
 * interleave (plan R3's "keep packed as a fast-path").  For those, and for
 * text mode, we release any trap and return FALSE so vga_mem_ept_update /
 * cirrus_update_bank fall through to the legacy EPT-direct path unchanged.
 * (Trapping them would have stored them interleaved while the legacy linear
 * renderers still read them linearly — that is exactly what broke scrncrc's
 * mode-13h CRC; keeping them legacy keeps those device tests passing.)
 *
 * When it does own the window it registers the 0xA0000-0xBFFFF (128K) MMIO
 * region and clears R+W on all 32 pages so every guest access funnels through
 * the engine — the full 128K is fine because svga_decode_addr rejects
 * out-of-window offsets internally, avoiding a stateful re-map dance.  The
 * smm-overlay / s3-owns early-returns upstream keep this off when not ours. */
/* Does the interleaved engine own the *current* mode?  Both the A0000 trap
 * (cirrus_mem_mapping_update) and the render arm key off this, so the write
 * layout and the read layout always agree.
 *
 * §one-representation.  VRAM is ONE plane-interleaved array; what a mode
 * changes is the ADDRESS FUNCTION into it, exactly as in hardware.  Two of
 * those functions matter here:
 *
 *   packed SVGA (SR07 bit0 -> packed_chain4):  byte a  ->  vram[a]
 *   plain-VGA chain-4 (mode 13h, DW mode):     byte a  ->  vram[4*(a&~3)|(a&3)]
 *
 * The first IS the identity, which is why packed SVGA can stay directly mapped:
 * the guest writing through EPT produces the canonical layout by itself, and
 * trapping it would buy nothing but VMEXITs.  The second is not, and cannot be
 * made so — direct mapping needs f(a&3, a&~3) = a, which consumes every VRAM
 * byte at the offsets divisible by 4 and leaves nowhere for the offsets that
 * planar and Mode X use.  Measured, not argued: tools/tests/device/vlayout.c
 * reads real data out of exactly those offsets on the oracle (the previous text
 * screen), which is the well-known "mode 13h uses 64K of the 256K" and the
 * reason Mode X exists.  So standard 256-colour is trapped.
 *
 * Text comes along too.  Its address function is the chain-2 one (char at
 * plane 0, attribute at plane 1, font at plane 2), the engine already
 * implements it, and vga_update_text / the font fetch de-interleave on the read
 * side.  Leaving text out was what kept the graphics->text crossings split
 * across two layouts — a mode-13h fill returning to text is Prince of Persia's
 * Ctrl+Q exit, and vlayout.c sees the same thing from the other direction: the
 * leftovers a 256-colour mode reads at the offsets it does not use ARE the
 * previous text screen, so they only agree with the oracle once text writes go
 * to the same array.
 *
 * CGA graphics came last (vga_render_cirrus_cga): its writes take the engine's
 * chain-2 path, so the reader differs from the legacy one only in the fetch.
 * With it the migration is complete — every mode the card decodes at 0xA0000
 * now reads and writes ONE array, and packed SVGA is in it too by identity. */
/* §blank — is the display turned off right now?
 *
 * 86Box svga_recalctimings: `!scrblank && (crtc[0x17] & 0x80) && attr_palette_
 * enable` picks a real renderer, otherwise svga_render_blank.  Exactly those
 * three signals, all of which vga_regs.c already decodes.  Only legacy
 * standard-VGA modes consult this — see the call site for why the SVGA/VBE
 * paths must not.
 *
 * SR00 (the sequencer resets) is deliberately NOT one of them, though a fourth
 * term for it used to be here.  Both references leave it out of the black-screen
 * decision: 86Box's scrblank tracks SR01 bit5 alone (vid_svga.c:329), and Bochs
 * puts the resets in skip_update() — the previous frame stays, the screen does
 * not go black (vgacore.cc:1282).  It matters because SR00=01 … SR00=03 is the
 * standard bracket around a register walk: on hardware the sequencer is down for
 * the microseconds between two OUTs, while OUR renderer samples asynchronously
 * at ~60 Hz and turns that instant into a whole black frame that no real display
 * ever shows.  Measured by tools/tests/device/b8probe.c steps 0A-0C: our axis
 * went black there and the oracle kept drawing. */
BOOLEAN cirrus_engine_owns_mode(void)
{
    if (!vs.cirrus.active) return FALSE;
    /* §identity-needs-both — SR07 bit0 alone does NOT make the address function
     * the identity.  In the reference the identity branch is guarded by TWO
     * terms, not one (svga_core.c:89 / :274, ported verbatim from 86Box
     * svga_write_common / svga_read_common):
     *
     *     (svga->chain4 && (svga->packed_chain4 || svga->force_old_addr))
     *         -> writemask2 = 1 << (addr & 3); addr &= ~3;   i.e. vram[a]
     *
     * `packed_chain4` is SR07 bit0; `chain4` is SR04 bit3.  With chain4 CLEAR the
     * branch is not taken no matter what SR07 says, and the access falls through
     * to chain2 / `addr <<= 2` — the plane-interleaved store, the same one every
     * other mode the engine owns uses.  We keyed the exemption off SR07 alone, so
     * SR07 bit0 = 1 with chain4 = 0 was stored plane-separated here and
     * interleaved on the oracle.
     *
     * Measured — vgafuzz 500 cases, the `rb` (aperture read-back) channel:
     *   04A  base=text80x25  SR04=03 SR07=0D   ours CC6CE34E / oracle FDB87A54
     *   0E2  base=svga800x8  SR04=02 SR07=01   ours 5463FA05 / oracle D73C6986
     * Both have SR07 bit0 set and chain4 clear; both diverge only in the aperture
     * offsets where the two layouts alias (0x6000-0x67FF, which interleaved is
     * 0x18000 = the B8000 text page).  Neither layout is self-inconsistent, which
     * is why the guest's own read-back could never show this until the same VRAM
     * was reached through a second path.
     *
     * The scan-out needs NO change to follow: SR07 bit0 still selects
     * CIRRUS_RENDER_PACKED_SVGA (that override is unconditional in
     * gd54xx_recalctimings), and its reader walks VRAM linearly from the display
     * start — which is exactly what 86Box's svga_render_8bpp_* does over the same
     * single array.  Write transform and scan-out transform differing over one
     * array IS the hardware; what must not differ is the ARRAY.
     *
     * This is deliberately NOT the wider "move all of packed SVGA to the engine"
     * change: chain4 = 1 packed SVGA (the Windows SVGA desktop) genuinely is the
     * identity in the reference and stays legacy-direct, so the colour-bar
     * regression that change caused is not reachable from here. */
    /* GRE[4] (TRM §8.24): host access to display memory is disabled — the
     * window must trap so gd54xx_write can drop it. */
    if (cirrus_gre() & 0x18) return TRUE;   /* GRE[4]/[3]: reads blocked too */
    if (!vga_dispmem_on()) return TRUE;           /* PCI04 b1 · MISC b1 */
    { extern BOOLEAN cirrus_memsys_armed(void);
      if (cirrus_memsys_armed()) return TRUE; }      /* §cl-sys-a0000 stream */
    if ((vs.cirrus.sr[0x07] & CIRRUS_SR7_BPP_SVGA) && vs.sequencer.chain_four)
        return FALSE;                                            /* identity */
    return TRUE;             /* text, CGA, 16-colour planar, 256-colour VGA */
}

/* §start-latch — the display start the address counter loads at each vertical
 * retrace, and the row step it advances by.  On this card BOTH are wider than
 * the standard-VGA registers that name them, and the extra bits live in the
 * Cirrus extended CRTC (86Box gd54xx_recalctimings, vid_cl54xx.c:1892/:1942):
 *
 *     rowoffset    = CR13 | ((CR1B & 0x10) << 4)          9 bits
 *     memaddr_latch= CR0C:CR0D | ((CR1B & 0x01) << 16)    MA16
 *                              | ((CR1B & 0x04) << 15)    MA17  (>= GD5420)
 *                              | ((CR1B & 0x08) << 15)    MA18  (>= GD5426)
 *                              | ((CR1D & 0x80) << 12)    MA19  (>= GD5430)
 *                              + ((CR08 & 0x60) >> 5)     byte panning
 *
 * We are a GD5446, so every one of those guards holds.
 *
 * §one reader.  The packed-SVGA geometry (vga_cirrus_geometry) already decoded
 * all of this correctly; the standard-VGA renderers read the two raw registers
 * instead and so ignored every extension bit.  Measured on vgafuzz, over the
 * modes those renderers serve: with CR1B's four extension bits all clear the
 * axes agreed on 88 of 92 cases, and with any of them set on 27 of 77.
 *
 * With the card inactive these are plain VGA registers and carry no extension. */
UINT32 cirrus_rowoffset(void)
{
    UINT32 ro = vs.CRTC.reg[0x13];
    if (vs.cirrus.active)
        ro |= ((UINT32)(vs.CRTC.reg[0x1b] & 0x10)) << 4;
    /* S3's own row-offset extension (86Box s3_recalctimings, vid_s3.c:4857):
     * CR51[5:4] are bits 9:8, CR43[2] is the 0x100 alternative, and a zero
     * rowoffset means 256 — the card cannot fetch nothing.  Unconditional, as
     * upstream is: it applies in the standard-VGA branch too (`(crtc[0x67] &
     * 0xc) != 0xc`), so a mode that inherits a nonzero CR51 gets the same stride
     * the reference gives it. */
    if (vs.s3.active) {
        if (vs.s3.crtc[0x51] & 0x30)      ro |= ((UINT32)(vs.s3.crtc[0x51] & 0x30)) << 4;
        else if (vs.s3.crtc[0x43] & 0x04) ro |= 0x100;
        if (!ro)                          ro  = 0x100;
    }
    return ro;
}

/* CR5E[2:0] Graphics Double Buffer Control (TRM 9870-9895): buffer 1 starts at
 * the beginning of the frame buffer, buffer 2 at Screen Start A.  010 forces
 * buffer 1, 011 buffer 2, 111 switches at the end of every BitBLT when GR33[4]
 * is set (8386-8389), and so does the video buffer under CR5E[5:4] = 11.
 * 001 (VSYNC switching) and 100/101 (A18/A19 switching)
 * do not say what drives them — those keep Start A (partial; cl46res cr5e_*,
 * gr33b4_flip).  Host-only (vs is a raw snapshot head). */
static BOOLEAN g_cl_buf1;            /* 111 mode: TRUE = buffer 1 shown */
/* CR5E[5:4] = 11 (TRM 9853-9854, Table 9-19 14724-14725): the VIDEO window's
 * display buffer switches at the completion of a BitBLT with GR33[4] = 1.
 * Which one shows first is not stated (ours: buffer 1).  Host-only.
 * (cl46ovl dbuf_11_blt) */
static BOOLEAN g_cl_vbuf2;
BOOLEAN cirrus_video_buf2(void)
{
    UINT32 m = ((UINT32)vs.CRTC.reg[0x5E] >> 4) & 3u;
    return m == 1u || (m == 3u && g_cl_vbuf2);
}
void cirrus_blt_done_flip(void)
{
    if (!vs.cirrus.active || !(vs.cirrus.gr[0x33] & 0x10)) return;
    if ((vs.CRTC.reg[0x5E] & 0x07) == 0x07) {
        g_cl_buf1 = !g_cl_buf1;
        vga_raster_note_sa(cirrus_start_latch());   /* §edge-latch — the raster reads it at retrace */
    }
    if (((vs.CRTC.reg[0x5E] >> 4) & 3u) == 3u) g_cl_vbuf2 = !g_cl_vbuf2;
}

UINT32 cirrus_start_latch(void)
{
    UINT32 sa = ((UINT32)vs.CRTC.reg[0x0c] << 8) | vs.CRTC.reg[0x0d];

    if (vs.cirrus.active)
        sa |= (((UINT32)(vs.CRTC.reg[0x1b] & 0x01)) << 16)
            | (((UINT32)(vs.CRTC.reg[0x1b] & 0x04)) << 15)
            | (((UINT32)(vs.CRTC.reg[0x1b] & 0x08)) << 15)
            /* CR1D[7] = MA19 from the GD5430 on (86Box gd54xx_recalctimings) — absent on a 5428 */
            | (cirrus_chip_id() >= CIRRUS_ID_CLGD5430 ? (((UINT32)(vs.CRTC.reg[0x1d] & 0x80)) << 12) : 0);
    if (vs.cirrus.active && cirrus_chip_id() >= CIRRUS_ID_CLGD5446) {   /* CR5E double-buffer: 5446 capture */
        UINT8 db = (UINT8)(vs.CRTC.reg[0x5E] & 0x07);
        if (db == 0x02 || (db == 0x07 && g_cl_buf1))
            sa = 0;                                   /* buffer 1 */
    }

    /* S3's start-address extension — the same latch s3_decode_mode() already
     * uses for the enhanced renderer (86Box `memaddr_latch |= ma_ext << 16`,
     * vid_s3.c:4855, from CR69[4:0] with CR51[1:0] over bits 3:2).  It belongs
     * HERE, not only there, because every scan-out reads its start through this
     * function; without it the shared path would scan from 0 while the card is
     * displaying a page 256 KB up. */
    if (vs.s3.active)
        sa |= ((UINT32)vs.s3.ma_ext) << 16;

    /* Byte panning — CR08 bits 6:5, added by both the generic and the Cirrus
     * recalctimings.  Not a Cirrus extension; it was simply never read. */
    return sa + (UINT32)((vs.CRTC.reg[0x08] & 0x60) >> 5);
}

/* §layout-SSOT — which VRAM representation the A0000 datapath is CURRENTLY wired
 * to.  cirrus_engine_owns_mode() is the *decision*; this is the *installed state*.
 * The renderer must dispatch on THIS, never on a freshly-evaluated predicate: the
 * predicate's inputs (GR05 shift_reg, CRTC17, SR04 chain4, SR07, GR06) change at
 * different instants than the EPT/MMIO trap is re-installed, and whenever the two
 * disagree the guest's bytes are stored in one layout and read back in the other
 * (Prince of Persia's Ctrl+Q exit did exactly this: 49K writes went to the legacy
 * plane-separated path while the interleaved renderer read them → colour-block
 * garbage instead of the Korean DOS screen). */
static BOOLEAN g_cirrus_engine_mapped;
/* §mem-stat — [mem] 줄의 A0000 상태에 «누가 창을 쥐고 있나» 를 보태려고 (Cirrus 의 청구는 레거시 핸들과 다른 변수다). */
int cirrus_a0000_claim(void) { return g_cirrus_hole_mapped ? 2 : (g_cirrus_engine_mapped ? 1 : 0); }
BOOLEAN cirrus_engine_mapped(void) { return g_cirrus_engine_mapped; }

/* §one-decision — mirror of 86Box gd54xx_recalctimings (vid_cl54xx.c:1866): the
 * scan-out interpretation is chosen HERE, from the registers, and stored.  The
 * render loop switches on the stored value only.
 *
 * Order matters and mirrors which assignment upstream makes LAST: alphanumeric
 * (GR06 bit0 AND AR10 bit0) wins outright, then the Cirrus extended packed modes
 * (SR07 bit0 — these carry their own pitch and display-start extensions), then
 * standard-VGA 256-colour (chain-4 mode 13h or unchained Mode X), else 16-colour
 * planar. */
static cirrus_render_mode_t g_render_mode = CIRRUS_RENDER_TEXT;

void cirrus_recalctimings(void)
{
    cirrus_render_mode_t m;

    /* ALPHA FIRST, then SR07.  The precedence is whichever assignment upstream
     * makes LAST, and gd54xx_recalctimings makes the alpha one last:
     *
     *   :1929  if (seqregs[7] & CIRRUS_SR7_BPP_SVGA)  render = 8bpp_low/highres
     *   :1950+ hidden-DAC nibble                      render = 15/16/24/32bpp
     *   :2100  if (!(gdcreg[6] & 1) && !(attrregs[0x10] & 1))
     *                                                 render = text_40/text_80
     *
     * so a state that is alphanumeric by BOTH bits goes to the character
     * generator no matter what SR07 says.  Only the second half of that
     * condition keeps the extended serializer: with AR10 bit0 SET, GR06 bit0
     * alone does not hand the screen back.
     *
     * That second half is why this is not a revert.  The precedence was this way
     * round once before, when the alpha test was GR06 bit0 ALONE, and a packed
     * SVGA screen with GR06 bit0 clear came out black — pixels rendered as cells
     * (vgacase 0E/0F/10).  The test has since become the two-bit §one reader
     * (vga_alphanumeric), which those cases do not satisfy.
     *
     * It also had to wait for the text renderer.  Landing it while that path was
     * still Bochs-shaped moved 25 packed-text cases onto a renderer that could
     * not draw them — measured crc 49 -> 47 but dims 0 -> 3, a regression on a
     * higher-authority channel.  With §text-one-function in (fb8574e) the
     * destination is the reference's own walk. */
    if (vga_alphanumeric())               /* §one reader — GR06 bit0 AND AR10 bit0 */
        m = CIRRUS_RENDER_TEXT;
    else if (vs.cirrus.sr[0x07] & CIRRUS_SR7_BPP_SVGA)
        m = CIRRUS_RENDER_PACKED_SVGA;
    /* §render-pick-is-GR05 — the pixel format the SERIALIZER produces is GR05
     * bits 6:5 and nothing else.  86Box svga_recalctimings (vid_svga.c:855) is a
     * plain switch on `svga->gdcreg[5] & 0x60`: 0x00 -> 4bpp planar, 0x20 -> 2bpp
     * CGA, 0x40/0x60 -> 8bpp+.  SR04's chain-4 bit does not appear in it — the
     * whole function mentions chain4 nowhere — because chaining is about how the
     * CPU reaches VRAM, not about how many bits the shifter emits per dot.
     *
     * We had `|| vs.sequencer.chain_four` here and it is an invention.  It costs
     * nothing on the modes that motivated it (mode 13h and Mode X both set GR05
     * shift_reg = 2, so they are picked by the canonical term) and it is wrong
     * for every state that chains without asking for the 256-colour shift.
     *
     * Measured — vgafuzz case 005 (SR04=0A so chain4 ON, GR05=00 so shift_reg 0):
     * the oracle's frame contains exactly 16 distinct colours, the standard
     * EGA/VGA sixteen, and ours contained 248 out of the full DAC.  Two different
     * pixel formats over the same bytes; the colour histogram said which.
     *
     * BOTH of the reference's 256-colour cases, not just one: the switch reads
     * `case 0x40: case 0x60:`, so shift_reg 3 is 8bpp exactly as shift_reg 2 is.
     * We tested `== 2` and sent shift_reg 3 to the planar arm.  The invented
     * chain-4 term had been hiding it — those states usually chain, so they were
     * reaching the right renderer by the wrong route, and removing the term put
     * all 22 of them (100% of that bucket) on the wrong one. */
    else if (vs.graphics_ctrl.shift_reg >= 2)
        m = CIRRUS_RENDER_PACKED_VGA;
    /* §render-pick-is-GR05, second half.  0x20 -> 2bpp, and that is the ONLY
     * route to the CGA shifter.  CR17 bit0 is not a renderer selector: it is the
     * MA13 <- scanline substitution, which the reference applies inside the
     * address remap (vid_svga_render.c, `addr = (addr & ~0x8000) | ((scanline &
     * 1) ? 0x8000 : 0)`) — and which vga_scan_remap already applies here.  So a
     * 640x200x2 CGA mode reaches the screen the way real VGA draws it: the 4bpp
     * planar shifter, with AR12's plane enable leaving only plane 0.
     *
     * We routed shift_reg==0 with CR17 bit0 clear to the CGA renderer as well,
     * "mirroring the legacy dispatch" — which mirrors Bochs, not this card.  It
     * put the interleave in the renderer AND in the remap, i.e. twice.
     *
     * Measured: of the 500 fuzz cases, the ones in exactly that state were 18
     * failing and 0 passing before this — the only bucket at a clean 100%. */
    else if (vs.graphics_ctrl.shift_reg == 1)
        m = CIRRUS_RENDER_CGA;
    else
        m = CIRRUS_RENDER_PLANAR16;

    g_render_mode = m;
}

cirrus_render_mode_t cirrus_render_mode(void) { return g_render_mode; }

/* §hwc-base — WHERE the hardware cursor's 2bpp AND/XOR pattern lives.
 *
 * The usual rule is "the last 16 KB of display memory", slot-selected by SR13:
 *     addr = (vram_size - 0x4000) + (SR13 * 256)
 * and that is what 86Box computes, unconditionally (vid_cl54xx.c:831).
 *
 * ★It is NOT unconditional on the real part.  In a STANDARD-VGA 16-colour
 * planar mode the pattern is fetched from a fixed **2 MB-relative** base
 * instead.  Bochs models exactly this and labels the two arms
 * (svga_cirrus.cc:1570):
 *
 *     if (svga_dispbpp == 4) hwc_offset = 0x200000 - 16384;   // VGA
 *     else                   hwc_offset = memsize_mask - 16383;   // Cirrus
 *
 * and it sets `svga_dispbpp = 4` for exactly SR07 bit0 clear + shift_reg 0 +
 * graphics (svga_cirrus.cc:1681-1693) — which is this card layer's
 * CIRRUS_RENDER_PLANAR16 decision, already made once in cirrus_recalctimings.
 *
 * MEASURED, and this is why the rule is the hardware's and not Bochs's
 * invention: with the vendor's own CL-GD5436/46 v1.14 Win3.1 driver at
 * 640x480x16 on a 4 MB card, the cursor pattern is in VRAM at **0x1FFD00**
 * (SR13 = 0x3d → 0x1FC000 + 0x3D00) and the whole 4 MB top is zero
 * (`prun vramdump`, 2026-07-31).  A driver writes where the chip reads; the
 * chip it was written for is the one that ships with this ROM.
 *
 * Evaluated at DRAW time, not at the SR12/SR13 write: the base depends on the
 * current mode, which moves independently of those registers.
 */
UINT32 cirrus_hwc_addr(void)
{
    UINT32 xsize = (vs.cirrus.sr[0x12] & 0x04) ? 64u : 32u;
    UINT32 slot  = (xsize == 64) ? (UINT32)(vs.cirrus.sr[0x13] & 0x3c)
                                 : (UINT32)(vs.cirrus.sr[0x13] & 0x3f);
    UINT32 base  = (g_render_mode == CIRRUS_RENDER_PLANAR16)
                 ? (0x200000u - 0x4000u)
                 : (vs.memsize - 0x4000u);
    return base + (slot << 8);
}

/* §display-wrap — where the scan-out address counter WRAPS.
 *
 * 86Box gd54xx_recalctimings, one line (vid_cl54xx.c:2095):
 *
 *     svga->vram_display_mask = (svga->crtc[0x1b] & 0x02) ? gd54xx->vram_mask
 *                                                         : 0x3ffff;
 *
 * and every renderer applies it to EVERY fetch, not just to the start address
 * (`svga->vram[svga->memaddr & svga->vram_display_mask]`, and `memaddr &=
 * vram_display_mask` at the end of each scanline).  It is not a Cirrus oddity:
 * the Mach64, the OTI and the S3 all carry the same bit under a different name.
 * CR1B bit1 is "extended display addressing" — with it clear the card scans out
 * of the same 256 KB a standard VGA has, whatever is soldered on the board.
 *
 * We had no reader for it anywhere, so a display start past 256 KB scanned real
 * VRAM where the card would have wrapped back into the first 256 KB.  Measured —
 * vgafuzz case 009 (svga640x8, CR1B=2D so bit1 CLEAR, start 0x1C01A8): the
 * oracle drew the seeded fill, because 0x1C01A8 & 0x3FFFF = 0x1A8 lands inside
 * it, and we drew an entirely black frame from unwritten VRAM at 0x1C01A8.
 * 95.7% of that frame's pixels differed and the picture said which way. */
UINT32 cirrus_display_mask(void)
{
    UINT32 full = vs.memsize ? (vs.memsize - 1u) : 0u;

    /* S3: the scan-out wraps at 256 KB in STANDARD VGA modes unless CR32 bit6
     * says otherwise, and at full VRAM in enhanced ones (86Box s3_recalctimings,
     * vid_s3.c:4735-4737 — the enhanced arm sets `vram_display_mask =
     * s3->vram_mask`, the VGA arm `(crtc[0x32] & 0x40) ? 0x3ffff : vram_mask`).
     * We had no S3 arm at all, so a start address past 256 KB scanned VRAM that
     * nobody had written and the screen came back BLACK where the oracle drew.
     * Measured on vgafuzz-trio64 case 006: latch 0x424F + ma_ext 9 puts the
     * counter at 0x25093C (2.4 MB); masked to 0x3FFFF it is 0x1093C, and the
     * row-scan substitution then clears bits 15/16 down into the 32 KB the case
     * actually filled — which is exactly the striped picture the oracle draws and
     * we did not. */
    if (vs.s3.active) {
        if (vs.s3.crtc[0x31] & 0x08)              return full;   /* enhanced   */
        if (s3_streams_mode())                    return full;   /* streams    */
        if (!(vs.s3.crtc[0x32] & 0x40))           return full;
        return (full < 0x3FFFFu) ? full : 0x3FFFFu;
    }

    if (!vs.cirrus.active)                return full;
    if (vs.CRTC.reg[0x1b] & 0x02)         return full;
    return (full < 0x3FFFFu) ? full : 0x3FFFFu;
}

BOOLEAN cirrus_mem_mapping_update(void)
{
    if (!vs.memory) return FALSE;

    /* §cl-shadow — 그림자가 서 있으면 다시 판정만: 그대로면 사상을 다시 세우고 (오버레이 등이 바꿔 놓았을 수 있다) 끝 */
    if (g_sh_on) {
        cirrus_shadow_recheck();
        if (g_sh_on) { extern void cirrus_shadow_reassert(void); cirrus_shadow_reassert(); return TRUE; }
    }

    /* Settle the 0xB8000 BitBLT MMIO window first, BEFORE the interleaved
     * engine claims 0xA0000-0xBFFFF below.  They share the 0xB8000 page but are
     * mutually exclusive by mode (the BLT window needs packed SVGA, the engine
     * needs 16-colour planar); running this first lets the engine's page-perm
     * clear win whenever it takes over. */
    cirrus_update_mmio();

    /* §one-representation — 0xB0000-0xBFFFF is trapped unconditionally, in every
     * branch below and in the ones that return early.  It is the only way the
     * window stops being a second name for a VRAM offset. */
    cirrus_claim_bwindow();

    /* §linear-aperture (86Box gd543x_recalc_mapping's else-branch, vid_cl54xx.c:
     * 1823 `mem_mapping_disable(&svga->mapping)`).  With SR07's upper nibble set
     * AND packed SVGA on, the card has moved the framebuffer to the linear
     * aperture and the legacy banked window is DEAD — reads see an undriven bus,
     * writes go nowhere.  Take it as a full trap so both directions are served
     * (g_cirrus_hole_mapped makes the handlers above the dead-window arm), and
     * return TRUE so the two legacy owners stand down: vga_mem_ept_update()
     * would otherwise restore RW-direct, and cirrus_update_bank() would remap
     * the 16 pages onto GR09's bank offset — which is precisely the bug, the
     * Win3.1 24bpp driver's bank-clear writes landing in VRAM.
     *
     * Scoped to the 64K legacy window (0xA0000-0xAFFFF), not the full 128K the
     * engine takes.  0xB0000-0xBFFFF is not ours to kill here: 0xB8000 is the
     * BitBLT MMIO window, which is live in exactly this mode (packed SVGA is its
     * precondition) and is owned by cirrus_update_mmio() just above, and the
     * pages above it are the text alias that cirrus_update_bank() never touches
     * and so never restores.  The measured evidence — vgamset's w0=/w1= probes —
     * is at 0xA0000 and 0xA8000, inside this range.
     *
     * Ordered BEFORE the engine check because engine_owns_mode() is false in
     * packed SVGA: without this branch the packed path fell straight through to
     * the legacy owners. */
    if (cirrus_linear_aperture()) {
        if (vga_aperture_trapped()) vga_mem_ept_release();  /* §layout-SSOT */
        if (!g_cirrus_hole_mapped)
            debug_printf(DBG_CLS_GEOM, "A0000 window OFF: linear aperture "
                         "(SR07=%02x)\n", (UINT64)vs.cirrus.sr[0x07]);
        g_cirrus_hole_mapped = TRUE;
        g_cirrus_engine_mapped = FALSE;
        cirrus_mmio_claim(0x10000);
        return TRUE;
    }
    if (g_cirrus_hole_mapped) {
        debug_printf(DBG_CLS_GEOM, "A0000 window ON (SR07=%02x)\n",
                     (UINT64)vs.cirrus.sr[0x07]);
        g_cirrus_hole_mapped = FALSE;
        cirrus_mmio_release();     /* the arm below / the legacy owners re-claim */
    }

    /* §one-representation, scoped to the modes whose RENDERER reads the engine
     * layout.  The interleaved store must own the aperture wherever a mode flip
     * could otherwise leave bytes written in one layout to be read back in the
     * other — text <-> 16-colour planar <-> standard 256-colour (mode 13h /
     * Mode X), which is the Prince-of-Persia exit path.
     *
     * Cirrus packed SVGA is included only where the reference's identity branch
     * does NOT fire — SR07 bit0 set with SR04 chain-4 CLEAR (§identity-needs-both
     * above).  The chain-4 half stays out: there the address function really is
     * vram[a], the guest writing through EPT produces the canonical layout by
     * itself, and routing it through the engine's banked / ADDR_BY8 transform is
     * what made the Windows SVGA desktop come out as colour bars while
     * CPU-written glyphs stayed correct. */
    /* ★§banked-svga — MEASURED DEFECT, NOT YET FIXED (2026-08-15).
     *
     * Packed SVGA with the legacy window still alive (SR07 bit0 set, upper
     * nibble clear) leaves 0xA0000 to the EPT-direct legacy owner below.  The
     * standing reason is about the ADDRESS FUNCTION only ("the identity really
     * is vram[a]"), and that half is true — but the window carries two more
     * transforms the CPU cannot apply for itself:
     *
     *   - the GR09/GR0A BANK fold (86Box gd54xx_write: `(addr & 0x7fff) +
     *     extra_banks[...]`), and
     *   - GR0B's EXT_WRITE, i.e. Cirrus write modes 4/5, where ONE written byte
     *     colour-expands into 8 or 16 pixels at addr<<1.
     *
     * EPT-direct applies neither, so those stores land at the wrong offset and
     * un-expanded.  Measured against the oracle on the Win95 first-boot dialog
     * (experiments/win95-gui-start.ini): the caption close button and the
     * message-box icon were the ONLY pixels in the whole frame that differed,
     * and 86Box drew exactly them through here with SR07=01 GR09=08 GR0B=2e
     * wmode=4 — a 0x20000 bank and a colour expand, both dropped on our side.
     *
     * ★Claiming the window here is NOT sufficient, and was tried: routing these
     * accesses through gd54xx_write garbled all the ordinary text, because our
     * identity arm (`chain4 && (packed_chain4 || force_old_addr)`, svga_core.c)
     * does not fire where the reference's does — 86Box's Cirrus never sets
     * force_old_addr, so the arm hangs entirely on SR04 chain-4, and ours came
     * out different.  Fix that arm FIRST, then take the window; the two are one
     * change, not two.  Renderer note: g_cirrus_engine_mapped is the SCAN-OUT
     * layout selector (§layout-SSOT) and packed SVGA scans out packed — owning
     * the window and choosing the layout are separate questions. */
    if (!vs.cirrus.active || !cirrus_engine_owns_mode()) {
        cirrus_mmio_release();
        g_cirrus_engine_mapped = FALSE;
        return FALSE;
    }

    /* §layout-SSOT — ONE owner of 0xA0000, not merely one that believes it owns.
     *
     * The legacy vga_mem.c path registers 0xA0000-0xAFFFF too, and mmio_dispatch
     * serves whichever region sits in the LOWER slot.  vga_mem_ept_update()
     * early-returns as soon as this function starts taking the aperture, so a
     * legacy registration made while we were released is never torn down — it
     * just keeps winning the address.  That is not hypothetical: a VBE mode set
     * releases us, the legacy path then claims the slot we just freed, and on the
     * way back to 16-colour planar we re-register at a HIGHER slot.  The guest's
     * writes then go down the legacy plane-separated store (vram[(p<<16)+o])
     * while engine_mapped stays TRUE and the renderer reads the interleaved one
     * (vram[(off<<2)|p]) — every register agrees, the guest's own read-back
     * agrees (it comes back through the same window), and only the SCREEN is
     * wrong.  Permanently: nothing ever unregisters the loser.
     *
     * Measured on svgaback: control had vga_slot=-1 cirrus_slot=0; after one VBE
     * 640x480x8 visit, vga_slot=0 cirrus_slot=12 with owner_slot=0 — the frame
     * came back as uniform noise because each pixel's four plane bits were read
     * from four unrelated addresses.  ([geom] M reports these three numbers.) */
    if (vga_aperture_trapped()) vga_mem_ept_release();

    if (g_cirrus_mmio_handle < 0)
        g_cirrus_mmio_handle = mmio_register(0xA0000, 0x20000, 0x00000, &vs,
                                             cirrus_mmio_read, cirrus_mmio_write);
    mmio_set_write_bulk(g_cirrus_mmio_handle, cirrus_mmio_write_bulk);

    for (UINT32 i = 0; i < 32; i++)
        vm_set_page_perm(vcpu, 0xA0000 + i * GUEST_PAGE_SIZE, FALSE, FALSE, FALSE);

    g_cirrus_engine_mapped = TRUE;
    return TRUE;
}

/* ══ §cl-shadow — 평범한 13h 의 A0000 창을 그림자 RAM 으로 (12-19 · 사용자 «그림자 RAM 으로 구현해 봐») ══════════════════
 *
 * 왜: 13h (체인-4) 의 주소 함수 a → vram[((a & ~3) << 2) | (a & 3)] 는 항등이 아니라 (머리말 §one-representation · vlayout.c 실측)
 *   창을 VRAM 에 직접 사상할 수 없고, 그래서 바이트마다 덫이었다.  HV 에선 쓰기마다 exit — WHPX 는 coalesced MMIO 가 없어
 *   ~10 µs 씩 (DOS Quake 13h: Cirrus HV 는 Trio64 의 수 분의 일 · HYBRID 는 JIT 로 피했다).
 * 무엇: 레지스터가 «평범한 13h» (§vga-fastwrite 의 FW_M13 · 맵 모드 1 = A0000 64 K · 읽기 모드 0 · GRE 게이트 열림 · BLT 스트림
 *   없음) 인 동안 A0000-AFFFF 16 쪽을 호스트 버퍼 (그림자) 에 읽기·쓰기 직접 사상한다.  이 모양의 쓰기는 «값을 그 자리에» 뿐이라
 *   순서와 무관하다 — 나중에 그 자리로 옮기면 같은 VRAM 이 된다.  읽기도 같은 주소 함수라 (svga_read_common 체인-4) 그림자가 답한다.
 *   내보냄 (그림자 → VRAM): 마지막 내보냄의 사본 (g_sh_clean) 과 다른 바이트만 — 그래서 LFB 로 쓴 바이트를 덮지 않는다.
 *     렌더 띠마다 (vga_render · 작업 스레드) · 귀선 얼림 복사 직전 · 꺼질 때.
 *   꺼짐 (내보낸 뒤 덫으로): 모양·은행이 바뀌는 포트 쓰기 (vga_io_write 뒤 재판정) · 사상 갱신 · BLT 시작 · 스냅샷 저장.
 *   켜짐: 위 모양에서 덫에 걸린 쓰기 하나 뒤 (JIT 구간은 16 KB 쌓인 뒤 · §cl-shadow-jit · 그 쓰기까지 VRAM 에 든 뒤 VRAM → 그림자).
 * 대가 (사용자 12-19 승인): ① 그림자 동안의 읽기는 래치를 안 채운다 — 13h 에서 읽고 다른 읽기 없이 쓰기 모드 1 로 바꿔 그 래치를
 *   쓰면 마지막 «덫» 읽기의 래치가 쓰인다.  ② 그 사이 LFB 로 VRAM 을 읽으면 아직 안 내보낸 바이트 (≤ 띠 하나) 는 옛 값.
 *   ③ VGATRACE · VRAM 감시 · 자가 검사 (VGA_FASTWRITE=2) 판에선 안 켠다.  ④ JIT_ONLY 판에선 안 켠다 (HV · HYBRID 만 — 페이서 청구도
 *   JIT_ONLY 의 일이라 함께 빠진다).
 * `CL_SHADOW=0` = 예전 (늘 덫). */
extern BOOLEAN hyb_hybrid_on(void);
extern BOOLEAN cirrus_memsys_armed(void);
extern volatile UINT64 g_vram_ugen;
static UINT8  *g_sh_clean;
static UINT8  *g_sh_old[16];
static UINT32  g_sh_key[5];
static volatile char g_sh_lock;
static int     g_sh_knob = -1;
static UINT64  g_sh_n_on, g_sh_n_off, g_sh_n_flush, g_sh_n_bytes;
static inline void sh_lock(void)   { while (__atomic_test_and_set(&g_sh_lock, __ATOMIC_ACQUIRE)) __builtin_ia32_pause(); }
static inline void sh_unlock(void) { __atomic_clear(&g_sh_lock, __ATOMIC_RELEASE); }

/* 그림자 버퍼 안의 hva 면 그 쪽의 원래 사상 (꺼지면 돌아갈 곳) · 아니면 0 — 스냅샷 크기 어림이 쓴다 (snapshot.c classify_page) */
UINT64 cirrus_shadow_orig_hva(UINT64 hva)
{
    UINT64 b = (UINT64)(UINTN)g_sh_buf;
    if (!b || hva < b || hva >= b + 0x10000u) return 0;
    UINT32 i = (UINT32)((hva - b) >> GUEST_PAGE_SHIFT);
    return (UINT64)(UINTN)(g_sh_old[i] ? g_sh_old[i] : vs.memory + i * GUEST_PAGE_SIZE);
}

void cirrus_shadow_init(void)
{
    if (g_sh_buf) return;
    g_sh_buf   = (UINT8 *)(UINTN)pmm_alloc_pages(16);            /* 게스트에 사상되는 쪽 — VRAM 과 같은 풀 (쪽 정렬) */
    g_sh_clean = (UINT8 *)malloc(0x10000u);
    if (!g_sh_buf || !g_sh_clean) { g_sh_buf = NULL; return; }
    memset(g_sh_buf, 0, 0x10000u); memset(g_sh_clean, 0, 0x10000u);
}
static BOOLEAN sh_allowed(void)                                   /* 레지스터와 무관한 조건 */
{
    if (g_sh_knob < 0) {
        const char *e = getenv("CL_SHADOW");
        g_sh_knob = !(e && e[0] == '0');
        serial_printf("[cirrus] §cl-shadow 평범한 13h 의 A0000 = %a\n", g_sh_knob ? "그림자 RAM (HV · HYBRID)" : "늘 덫 (CL_SHADOW=0)");
    }
    if (!g_sh_knob || !g_sh_buf || !guest_pages) return FALSE;
    if (!hyb_hybrid_on() && vcpu_cpu() != VCPU_CPU_HV_ONLY) return FALSE;   /* JIT_ONLY 는 예전 그대로 */
    /* 페이서 (g_mmio_pace_hook) 는 따지지 않는다 — 버스 시간을 청구하는 건 JIT_ONLY 의 장부뿐이고 (HV · HYBRID 의 게스트 시간은 벽시계 ·
     *   §mode-g) JIT_ONLY 는 위에서 뺐다.  박스 판의 기본 페이서 (JIT_PACE=5) 가 HV_ONLY 에도 갈고리를 단다. */
    if (g_vgatr_on || g_fw_mode == 2 || g_vram_watch_on) return FALSE;
    return TRUE;
}
static BOOLEAN sh_regs_ok(void)                                   /* sync 뒤 — 지금 레지스터가 그림자를 허락하나 */
{
    const svga_core_t *s = &vs.gd54xx.svga;
    return vs.cirrus.active && g_fw_shape == FW_M13 && ((s->gdcreg[6] >> 2) & 3) == 1 && s->readmode == 0
        && s->banked_mask == 0xffffu && g_cl_fw_lo == 0 && g_cl_fw_hi == 0x10000u && !(cirrus_gre() & 0x18)
        && g_cirrus_engine_mapped && !g_cirrus_hole_mapped && g_cirrus_mmio_handle >= 0
        && !cirrus_memsys_armed() && !smm_overlay_active() && cirrus_engine_owns_mode();
}
static void sh_key(UINT32 k[5])
{
    const svga_core_t *s = &vs.gd54xx.svga;
    k[0] = s->extra_banks[0]; k[1] = s->extra_banks[1]; k[2] = s->decode_mask; k[3] = s->vram_max; k[4] = s->vram_mask;
}
/* 창 오프셋 (4 의 배수) → 그 네 바이트가 사는 VRAM 자리 (gd54xx_fw_store 의 FW_M13 · 맵 모드 1 갈래 그대로 · 은행은 4 K 배수라
 *   네 바이트가 같은 dword 로 간다) · 없으면 ~0.  ★켤 때 굳힌 키로 센다 — 렌더 스레드의 내보냄이 vCPU 의 재판정 (sync 가 새 은행을
 *   쓴 뒤 · 끄기 전) 사이에 끼어도 옛 은행 자리로 간다 (그림자의 바이트는 옛 은행의 것이다). */
static inline UINT32 sh_dw(const UINT32 k[5], UINT32 off)
{
    UINT32 a = off & 0xffffu;
    a = (a & 0x7fff) + k[(a >> 15) & 1];
    a = ((a & 0xfffc) << 2) | ((a & 0x30000) >> 14) | (a & ~0x3ffffu);
    a &= k[2];
    if (a >= k[3]) return ~0u;
    return a & k[4];
}
static void sh_flush_locked(void)
{
    UINT8 *vr = vs.memory;
    if (!vr) return;
    UINT64 n = 0;
    for (UINT32 off = 0; off < 0x10000u; off += 64u) {
        if (!memcmp((const void *)(g_sh_buf + off), g_sh_clean + off, 64)) continue;
        for (UINT32 o = off; o < off + 64u; o += 4u) {
            UINT32 b = sh_dw(g_sh_key, o);
            for (UINT32 i = 0; i < 4; i++) {
                const UINT8 v = ((volatile UINT8 *)g_sh_buf)[o + i];   /* 한 번만 읽는다 — 게스트가 동시에 쓴다 */
                if (v == g_sh_clean[o + i]) continue;
                g_sh_clean[o + i] = v;
                if (b != ~0u) vr[b | i] = v;
                n++;
            }
        }
    }
    if (n) { g_vram_ugen++; g_sh_n_flush++; g_sh_n_bytes += n; }
}
void cirrus_shadow_flush(void)                                    /* 아무 스레드 — 렌더 띠 · 귀선 얼림 */
{
    if (!g_sh_on) return;
    sh_lock();
    if (g_sh_on) sh_flush_locked();
    sh_unlock();
}
static void sh_map(BOOLEAN on)
{
    for (UINT32 i = 0; i < 16; i++) {
        const UINT64 gpa = 0xA0000u + i * GUEST_PAGE_SIZE;
        if (on) vm_remap_page(vcpu, gpa, (UINT64)(UINTN)(g_sh_buf + i * GUEST_PAGE_SIZE), TRUE, TRUE, TRUE);
        else    vm_remap_page(vcpu, gpa, (UINT64)(UINTN)(g_sh_old[i] ? g_sh_old[i] : vs.memory + i * GUEST_PAGE_SIZE), FALSE, FALSE, FALSE);
    }
}
/* §cl-shadow-jit (12-30) — HYBRID 의 JIT 구간에서도 켠다.  전엔 HV 의 exit 자리에서만 켜서, 13h 로 들어간 순간의 엔진이 그 뒤를 정했다:
 *   DOS Heretic timedemo 가 HV 에서 시작하면 그림자 (28 틱) · JIT 에서 시작하면 데모 내내 바이트마다 덫 (62 틱) — 한 판 안에서 갈렸다.
 *   재사상은 끄는 쪽 (sh_off · 포트 쓰기) 이 이미 JIT 위에서 하던 것과 같다: 그 쪽의 TLB · 번역만 비우고, 옛 길로 늦게 온 접근은 처리기가
 *   그림자로 보낸다.  JIT 의 덫 쓰기는 exit 이 아니라 싸므로 (~0.1 µs) 켜기 값 (64 KB 두 벌 옮기기) 만큼 덫 쓰기가 쌓인 뒤에만 —
 *   모양을 자주 바꾸는 프로그램이 켜고 끄기만 되풀이하지 않게.  `CL_SHADOW_JIT=0` = 예전. */
#define SH_JIT_BYTES 16384u
static UINT32 g_sh_jit_n;                                         /* 마지막으로 꺼진 뒤 JIT 이 덫으로 쓴 바이트 */
static void sh_try_on(UINT32 n)                                   /* vCPU — 덫 쓰기 (n 바이트) 뒤 */
{
    if (g_sh_on) return;
    if (vcpu_cpu() != VCPU_CPU_HV_ONLY) {
        static int jit = -1;
        if (jit < 0) { const char *e = getenv("CL_SHADOW_JIT"); jit = !(e && e[0] == '0'); }
        if (!jit || (g_sh_jit_n += n) < SH_JIT_BYTES) return;
    }
    if (!sh_allowed() || !sh_regs_ok()) { g_sh_arm = FALSE; return; }
    g_sh_jit_n = 0;
    sh_lock();
    sh_key(g_sh_key);
    for (UINT32 o = 0; o < 0x10000u; o += 4u) {                   /* VRAM → 그림자 · 사본 */
        UINT32 b = sh_dw(g_sh_key, o);
        for (UINT32 i = 0; i < 4; i++) g_sh_buf[o + i] = g_sh_clean[o + i] = (b != ~0u) ? vs.memory[b | i] : 0xFF;
    }
    g_sh_on = 1;
    sh_unlock();
    for (UINT32 i = 0; i < 16; i++) g_sh_old[i] = guest_pages[(0xA0000u >> GUEST_PAGE_SHIFT) + i];
    sh_map(TRUE);
    if (g_sh_n_on++ < 4 || (g_sh_n_on & 0x3FF) == 0)
        serial_printf("[cirrus] §cl-shadow 켬 #%lu (%a · 은행 %x/%x · 꺼짐 %lu · 내보냄 %lu 번 %lu 바이트)\n",
                      g_sh_n_on, vcpu_cpu() == VCPU_CPU_HV_ONLY ? "HV" : "JIT", (UINT64)g_sh_key[0], (UINT64)g_sh_key[1], g_sh_n_off, g_sh_n_flush, g_sh_n_bytes);
}
static void sh_off(BOOLEAN flush)
{
    if (!g_sh_on) return;
    sh_lock();
    if (flush) sh_flush_locked();
    g_sh_on = 0;
    sh_unlock();
    sh_map(FALSE);
    g_sh_jit_n = 0;
    g_sh_n_off++;
}
void cirrus_shadow_off(void)  { sh_off(TRUE); }                   /* BLT 시작 · 스냅샷 저장 — 내보내고 덫으로 */
void cirrus_shadow_drop(void) { sh_off(FALSE); }                  /* 스냅샷 적재 — VRAM 이 새로 온다 */
void cirrus_shadow_reassert(void) { if (g_sh_on) sh_map(TRUE); }
/* 포트 쓰기 뒤 · 사상 갱신 머리 — 모양·은행이 그대로면 둔다 */
void cirrus_shadow_recheck(void)
{
    if (!g_sh_on) return;
    gd54xx_sync_if_dirty();
    UINT32 k[5]; sh_key(k);
    if (!sh_allowed() || !sh_regs_ok() || memcmp(k, g_sh_key, sizeof k)) sh_off(TRUE);
}
