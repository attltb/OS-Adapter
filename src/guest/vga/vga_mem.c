/*
 * vga_mem.c — VGA VRAM memory access emulation.
 *
 * Implements the VGA plane architecture with all four write modes
 * (0-3) and both read modes (0-1), including latches, raster
 * operations, and data rotation.
 *
 * These functions are called when the guest accesses the VGA memory
 * window (0xA0000-0xBFFFF) through EPT violation trapping (for
 * planar/Mode X modes) or can be called directly for software
 * emulation.
 *
 * Translated from Bochs vgacore.cc mem_read()/mem_write().
 */

#include <stdlib.h>              /* getenv — BANKWIN */
#include <string.h>              /* memcpy — §uvga 평면 워드 */
#include <stdio.h>               /* snprintf */
#include "guest/vga/vga_state.h"
#include "guest/vga/vga_device.h"
#include "guest/vga/vga_trace.h"
#include "guest/mmio.h"
#include "guest/smm.h"
#include "vm.h"
#include "guest/command.h"
#include "guest/vga/cirrus_gd54xx.h"   /* vram_watch_hit — §vram-watch */
#include "tools/serial.h"

/* The plane byte of ONE plane offset, in the card's single interleaved array
 * (§one-representation, vga_state.h vga_plane_addr).  An lvalue on purpose: the
 * write pipeline stores through it, so read and write cannot drift apart. */
/* VRAM wrap = the host allocation − 1 (vga_device.c vga_vram_size_set: 4 MB on every
 * card up to 4 MB — the GD5428's 2 MB too — and the card's size above that).  A power
 * of two set once before the guest runs, so `&` is what 86Box does
 * (`addr &= svga->vram_mask`).  `%` on vs.memsize cost a divl per plane store
 * (perf: ~30 % of vga_mem_write_byte on the S3 cards, Doom2 2026-09-21). */
extern UINT32 g_vga_vram_mask;
#define VGA_VRAM_MASK       g_vga_vram_mask
#define VGA_PLANE(off, pl)  vs.memory[vga_plane_addr((off), (pl)) & VGA_VRAM_MASK]

/* Color compare / don't care expansion table (Bochs ccdat) */
static const UINT8 ccdat[16][4] = {
    { 0x00, 0x00, 0x00, 0x00 },
    { 0xFF, 0x00, 0x00, 0x00 },
    { 0x00, 0xFF, 0x00, 0x00 },
    { 0xFF, 0xFF, 0x00, 0x00 },
    { 0x00, 0x00, 0xFF, 0x00 },
    { 0xFF, 0x00, 0xFF, 0x00 },
    { 0x00, 0xFF, 0xFF, 0x00 },
    { 0xFF, 0xFF, 0xFF, 0x00 },
    { 0x00, 0x00, 0x00, 0xFF },
    { 0xFF, 0x00, 0x00, 0xFF },
    { 0x00, 0xFF, 0x00, 0xFF },
    { 0xFF, 0xFF, 0x00, 0xFF },
    { 0x00, 0x00, 0xFF, 0xFF },
    { 0xFF, 0x00, 0xFF, 0xFF },
    { 0x00, 0xFF, 0xFF, 0xFF },
    { 0xFF, 0xFF, 0xFF, 0xFF },
};

/* ================================================================== */
/* Memory read                                                         */
/* ================================================================== */

/* Cirrus packed "scaled aperture" mode (INVESTIGATION §R4/R5).
 * In packed SVGA mode (SR07 bit0) the driver can widen the CPU aperture addressing
 * so each byte access spans 2^ashift consecutive VRAM bytes ("planes"): a read fills a
 * count-byte linear latch, the write-mode pipeline then deposits over that span (the
 * driver's block copy / fill fast path).  Real Cirrus / 86Box scale the address
 * `<<ashift` (vid_svga.c svga_write_common); our EPT/guest_pages-direct aperture is
 * byte-linear (×1), so the driver's pre-shifted addresses land ÷2^ashift → scatter.
 * We trap the aperture in this mode (vga_mem_ept_update) and run the scaled pipeline.
 *
 * The scale is gated by BOTH the GR0B extended-write bits AND the write mode, exactly
 * as 86Box svga_write_common (vid_svga.c ~1868): ADDR_BY16 scales ×16 only in write
 * mode 4/5, ADDR_BY8 scales ×8 only in write mode <4, and chain-4-off packed is the
 * ×4 default.  Returns ashift (2/3/4) or 0 for the normal ×1 linear aperture.
 * ★The write mode is GR05[2:0] under EXT_WRITE (cir_ewm).  It was read as GR5&3, so
 * modes 4/5 never reached the gate: a colour-expand write with no ADDR_BY8 (GR0B=24h,
 * GR05=44h — the GD5428 Win95 driver's text) stayed on the EPT-direct ×1 window and
 * landed as raw bytes at the top of VRAM (2026-11-20). */
/* The write mode the pipeline actually runs: GR05[2:0] while EXT_WRITE (GR0B[2])
 * is on — the extended modes 4/5 — else GR05[1:0] (86Box gd54xx_out GR0B/GR05). */
static UINT8 cir_ewm(void)
{
    return (vs.cirrus.gr[0x0b] & 0x04) ? (UINT8)(vs.cirrus.gr[0x05] & 7)
                                       : (UINT8)(vs.cirrus.gr[0x05] & 3);
}
/* Write address scale (86Box svga_write_common + gd54xx_write_modes45):
 *   ADDR_BY16 (GR0B[4] under EXT_WRITE) in write mode 4/5 → ×16 (16 bpp colour expand)
 *   write mode 4/5 otherwise → ×8 (`addr <<= 2` then the modes45 `<<= 1`)
 *   ADDR_BY8 in write mode 0-3 → ×8 · chain-4 off → ×4 · else ×1. */
UINT32 cirrus_scaled_ashift_write(void)
{
    if (!(vs.cirrus.active && (vs.cirrus.sr[0x07] & 0x01))) return 0;   /* not packed */
    UINT8 gr0b = vs.cirrus.gr[0x0b];
    UINT8 wm   = cir_ewm();
    if ((gr0b & 0x10) && (gr0b & 0x04) && (wm == 4 || wm == 5)) return 4;  /* ADDR_BY16 → ×16 */
    if (wm == 4 || wm == 5)                                     return 3;  /* modes 4/5 → ×8   */
    if (gr0b & 0x02)                                            return 3;  /* ADDR_BY8  → ×8   */
    if (!vs.sequencer.chain_four)                               return 2;  /* chain-4 off → ×4 */
    return 0;
}
/* Read address scale (86Box svga_read_common) — the write mode does not enter it. */
UINT32 cirrus_scaled_ashift_read(void)
{
    if (!(vs.cirrus.active && (vs.cirrus.sr[0x07] & 0x01))) return 0;
    UINT8 gr0b = vs.cirrus.gr[0x0b];
    if ((gr0b & 0x10) && (gr0b & 0x04)) return 4;              /* ADDR_BY16 */
    if (gr0b & 0x02)                    return 3;              /* ADDR_BY8  */
    if (!vs.sequencer.chain_four)       return 2;
    return 0;
}
/* The window has to be trapped whenever either direction is scaled. */
UINT32 cirrus_scaled_ashift(void)
{
    UINT32 w = cirrus_scaled_ashift_write();
    return w ? w : cirrus_scaled_ashift_read();
}

/* VRAM byte address of aperture gpa `addr` under scaled mode: bank-resolve the
 * aperture offset (mirrors 86Box gd54xx_write cl_off), then scale <<ashift. */
static UINT32 cir_scaled_vaddr(UINT32 w, UINT32 ashift)
{
    UINT32 ap    = w;
    UINT32 cloff = (ap & 0x7fffu) + vs.cirrus.bank_base[(ap >> 15) & 1];
    return (cloff << ashift) & VGA_VRAM_MASK;
}

/* THE latch, and there is one of it — because the card has one.
 *
 * 86Box keeps a single `svga->latch` that EVERY read path fills (planar,
 * chain-4, packed/fb_only alike) and every write path consumes.  We had grown
 * three stores instead: this one for the Cirrus scaled aperture, the ported
 * engine's `svga_core_t.latch` for the modes it owns (text / CGA / 16-colour
 * planar / 256-colour VGA), and `graphics_ctrl.latch` for the legacy planar
 * path.  Each was filled only by reads through its own path, so a read in one
 * mode never reached a masked write in another — and the latch is exactly the
 * state that is supposed to survive that crossing.
 *
 * Measured, both of the verifier's remaining rows were this one split:
 *   vgacase 15 — packed SVGA, map mask 4, bit mask 00: the write stores the
 *     latch, and ours stored zeros (this array had never been filled: nothing
 *     before it ran through the scaled path) while the oracle stored the bytes
 *     its last read left.  Black screen against 32000 coloured pixels.
 *   vgacase 09 — the mirror image one step later: the scaled READ here filled
 *     this array, mode 12h's masked write consumed the ENGINE's, and ours came
 *     out carrying planar leftovers from before the SVGA visit.
 *
 * So point this path at the engine's latch: on Cirrus those are the only two
 * paths that ever run (the engine takes A0000 for every mode it owns, and this
 * file serves the packed/scaled remainder), which makes them one store again.
 * graphics_ctrl.latch below stays where it is — with a Cirrus present nothing
 * reaches it, and on S3 / no card the legacy path is the only one running, so
 * it is already self-consistent. */
#define CIR_LATCH (vs.gd54xx.svga.latch.b)

/* §window-decode — does the card answer at this address AT ALL?
 *
 * GR06 bits 3:2 pick where the banked aperture lives, and the reference enforces
 * it one layer ABOVE every mode-specific handler: the mapping itself is
 * registered at A0000 / B0000 / B8000 (86Box vid_svga.c:451-471, and the Cirrus
 * repeats it in gd543x_recalc_mapping, vid_cl54xx.c:1752-1776), and
 * svga_decode_addr rejects whatever falls outside (vid_svga.c:1840-1862).  With
 * the window at B0000/B8000 the card is simply absent from A0000: a read floats
 * to 0xFF on the ISA bus and a write is thrown away.
 *
 * It has to be checked HERE, before the VBE/packed and Cirrus-scaled branches,
 * for the same reason the reference checks it in the mapping: those branches are
 * mode routing, not address decoding.  Ours filtered by window only in the
 * planar tail, so a packed VBE read at A0000 with the window at B8000 came back
 * with live VRAM.  Measured: 30 of the 33 `rb` rows in the 500-case differential
 * fuzz were exactly that, and 28 of them were the packed SVGA base modes.
 */
/* §emm — WHERE the card ANSWERS, which is not the same question as how an
 * address inside it decodes.
 *
 * The S3's CR31 bit 3 (Enhanced Memory Mapping) does not modify GR06; it
 * overrides where the banked mapping is REGISTERED: 64 KB at 0xA0000
 * unconditionally (86Box s3_virge_updatemapping, vid_s3_virge.c:1068-1078,
 * "Enhanced mode forces 64kb at 0xa0000" — the GR06 switch is that `if`'s `else`
 * arm).  So with the bit set the card is absent from B0000/B8000 no matter what
 * GR06 says.
 *
 * ★AND NOTHING ELSE.  svga_decode_addr reads `gdcreg[6]` DIRECTLY for both the
 * offset subtraction and the bank gate (vid_svga.c:1890-1922) — the override is
 * not visible there.  The consequence is worth stating because it is not
 * obvious: with the bit set and GR06 pointing at B0000, the card answers at
 * A0000 and then decode_addr rejects the access anyway (`addr -= 0x10000` goes
 * negative), so the card is effectively dead in BOTH windows.
 *
 * Applying the override to the offset decode as well was measured and is wrong:
 * it moved the fuzz from 92 rows to 145 and `rb` — the highest-authority channel
 * — from 2 to 60, because the bank gate and the offset base both shifted.
 *
 * Card-gated inside the helper, exactly like s3_banked_window_dark() below it:
 * §shared-layer says a one-card symptom does not license a change to the shared
 * bottom, and this is not one — it is a card predicate the shared reader
 * consults, so no other card's behaviour moves. */
static BOOLEAN s3_enhanced_memory_mapping(void)
{
    return vs.s3.active && (vs.s3.crtc[0x31] & 0x08) != 0;
}

/* §window-refuse-count — 창이 안 열려 거절한 접근 수.  이상현상 순간에 같이 찍는다:
 * 「썼는데 되읽히지 않는다」류 증상은 여기서 조용히 만들어지고, 그 침묵이 곧 증상이다. */
UINT64 g_vga_window_refused;

/* ★§win-live (12-11 · 대조 벤치 J2) — 아래 두 검사 (S3 창 꺼짐 · 디스플레이 메모리 디코드) 는 w 와 무관하고 레지스터 · PCI 설정만 본다.
 *   바이트마다 다시 보던 것을 접근 (`vga_mem_read` · `vga_mem_write` 한 번) 마다 한 번으로 — VRAM 바이트 접근은 그 상태를 못 바꾼다.
 *   -1 = 접근 밖 (그 자리에서 본다).  거절 수는 예전처럼 바이트마다 센다. */
static INT8 g_win_live = -1;
static BOOLEAN vga_window_live_now(void) { return !s3_banked_window_dark() && vga_dispmem_on(); }
static BOOLEAN vga_window_decodes(UINT32 w)
{
    /* A card can take the aperture away on top of GR06.  The S3 does exactly
     * that in linear-framebuffer mode (§banked-dark in vbe.c) — the whole
     * 0xA0000-0xBFFFF banked window stops being decoded, which GR06 alone
     * cannot express.  Card-gated inside the predicate; no other card is
     * affected. */
    if (g_win_live >= 0) { if (!g_win_live) { g_vga_window_refused++; return FALSE; } }
    else {
    if (s3_banked_window_dark()) { g_vga_window_refused++; return FALSE; }
    if (!vga_dispmem_on()) { g_vga_window_refused++; return FALSE; }   /* PCI04 b1 · MISC b1 */
    }

    /* Enhanced mode: registered at 64 KB / 0xA0000, whatever GR06 holds. */
    if (s3_enhanced_memory_mapping())
        return w <= 0xFFFFu;

    BOOLEAN in;
    UINT32  rel = w;
    switch (vs.graphics_ctrl.memory_mapping) {
    case 1:  in = w <= 0xFFFFu; break;                              /* 64K at A0000  */
    case 2:  in = w >= 0x10000u && w <= 0x17FFFu; rel = w - 0x10000u; break;   /* 32K at B0000 */
    case 3:  in = w >= 0x18000u && w <= 0x1FFFFu; rel = w - 0x18000u; break;   /* 32K at B8000 */
    default: in = w <= 0x1FFFFu; break;                             /* 128K at A0000 */
    }
    /* SR4 b1 EXT MEM = 0: «memory access restricted to 16/32 KBytes» (DB014-B
     * 7208-7210, DB019-B 7887-7889) / «the effective memory size is 64K» (GD5446
     * TRM 5359-5361) — 16 KB of each plane, 32 KB of the odd/even pair.  Chain-4
     * needs the full array and is not affected (vgastd sr4_b1_*). */
    if (in && !vs.sequencer.extended_mem && !vs.sequencer.chain_four &&
        rel >= (vs.sequencer.odd_even ? 0x4000u : 0x8000u))
        in = FALSE;
    return in;
}

/* Byte-level VGA read — implements the planar latch / read-mode 0/1
 * pipeline.  Public vga_mem_read() loops over `size` bytes. */
/* §bankwin-ring — 뱅크가 걸린 동안의 0xA0000 창 접근을 그대로 남긴다.
 *
 * VBIOS 의 메모리 시험은 CR6A 로 뱅크를 걸고 창에 쓰고 되읽는다.  실패했을 때
 * «쓰기가 어디로 갔나 / 읽기가 무엇을 돌려줬나» 는 사후 VRAM 을 봐서는 알 수 없다
 * (시험이 끝나면 화면이 그 위를 덮는다).  그래서 접근 자체를 그 순간에 남긴다. */
#define BWR_N 512
typedef struct { UINT32 addr; UINT8 val; UINT8 wr; UINT16 bank; } bwr_t;
static bwr_t   g_bwr[BWR_N];
static UINT32  g_bwr_n;
/* §bankwin-arm — 기록은 **무장했을 때만** 돈다 (`BANKWIN=1`).
 *
 * 이 훅의 호출 지점은 VGA 창 접근 «바이트마다» 도는 핫패스다.  조사용 계측을 그
 * 자리에 상시로 두지 않는 것이 이 저장소의 규율이라, 여기서는 정적 int 하나로
 * 갈라 꺼진 회차의 비용을 0 으로 만든다.
 * ★이것은 아래 «조건 게이트를 두지 않는다» 와 다른 층이다: 무장한 뒤에는 창 전체를
 * 조건 없이 받는다(그 조건이 틀렸던 것이 원래 교훈이다).
 * ★그리고 꺼져 있으면 덤프가 그 사실을 말한다 — 침묵을 «그 일이 없었다» 로 읽는
 * 사고를 막는 유일한 방법이다. */
static int g_bankwin_on = -1;
static BOOLEAN bankwin_armed(void)
{
    if (g_bankwin_on < 0) { const char *e = getenv("BANKWIN");
                            g_bankwin_on = (e && *e && *e != '0') ? 1 : 0; }
    return g_bankwin_on != 0;
}
void bankwin_rec(UINT32 addr, UINT8 val, UINT8 wr)
{
    /* ★«뱅크가 걸린 동안» 이라는 조건 게이트는 두지 않는다.  그렇게 좁혔더니 0 건이
     * 나왔고, 0 건은 «그 일이 없었다» 가 아니라 «내 조건이 틀렸다» 일 수 있다. */
    if (addr < 0xA0000u || addr > 0xAFFFFu) return;
    if (g_bwr_n >= BWR_N) return;            /* fill-once: 처음이 원인에 가깝다 */
    bwr_t *e = &g_bwr[g_bwr_n++];
    e->addr = addr; e->val = val; e->wr = wr; e->bank = (UINT16)vs.s3.bank;
}
void bankwin_note_cr6a(UINT8 v)
{
    if (!bankwin_armed()) return;
    if (g_bwr_n >= BWR_N) return;
    bwr_t *e = &g_bwr[g_bwr_n++];
    e->addr = 0x6A6A6A; e->val = v; e->wr = 2; e->bank = (UINT16)vs.s3.bank;
}

void bankwin_dump(void)
{
    if (!bankwin_armed()) {
        serial_print("[bankwin] 꺼져 있다 — 기록 없음이 «접근이 없었다» 라는 뜻이 "
                     "아니다 (BANKWIN=1 로 무장한다)\n");
        return;
    }
    serial_printf("[bankwin] %u 건 기록됨\n", g_bwr_n);
    for (UINT32 i = 0; i < g_bwr_n && i < 24; i++)
        serial_printf("   %a A%04x bank=%02x val=%02x\n",
                      g_bwr[i].wr == 2 ? "CR6A<-" : g_bwr[i].wr ? "W" : "R",
                      g_bwr[i].addr & 0xFFFF,
                      (UINT32)g_bwr[i].bank, (UINT32)g_bwr[i].val);
}

/* §tvga — 읽기 파이프라인의 «평면» 몫 (odd/even 평면 고르기 · 래치 적재 · 읽기 모드 0/1).  창 판정 · Cirrus · VBE · chain-4 갈래가
 *   끝난 뒤의 몫이라 `vga_mem_read_byte` 와 텍스트 짧은 길 (§tvga) 이 «같은 코드» 를 부른다.  offset = 평면 오프셋 (창 기준). */
static inline __attribute__((always_inline)) UINT8 vga_read_planar(UINT32 offset)
{
    UINT32 rplane = (UINT32)vs.graphics_ctrl.read_map_select & 3u;
    UINT32 roff   = offset;
    if (vs.graphics_ctrl.odd_even) {
        rplane = (rplane & 2u) | (offset & 1u);
        roff   = offset & ~1u;
    }

    /* §one-representation — the latches come from the four planes of ONE plane
     * offset, which the reference reads as `vram[latch_addr | i]` with
     * latch_addr = offset << 2 (vid_svga.c:2110, computed BEFORE the branch
     * chain, which is why chain-2 moves the returned byte but not the latch). */
    switch (vs.graphics_ctrl.read_mode) {
    case 0:     /* Read mode 0: load latches, return selected plane */
        vs.graphics_ctrl.latch[0] = VGA_PLANE(offset, 0);
        vs.graphics_ctrl.latch[1] = VGA_PLANE(offset, 1);
        vs.graphics_ctrl.latch[2] = VGA_PLANE(offset, 2);
        vs.graphics_ctrl.latch[3] = VGA_PLANE(offset, 3);
        return VGA_PLANE(roff, rplane);

    case 1:     /* Read mode 1: color compare */
    {
        UINT8 cc = vs.graphics_ctrl.color_compare & 0x0F;
        UINT8 dc = vs.graphics_ctrl.color_dont_care & 0x0F;
        UINT8 l0, l1, l2, l3;

        l0 = vs.graphics_ctrl.latch[0] = VGA_PLANE(offset, 0);
        l1 = vs.graphics_ctrl.latch[1] = VGA_PLANE(offset, 1);
        l2 = vs.graphics_ctrl.latch[2] = VGA_PLANE(offset, 2);
        l3 = vs.graphics_ctrl.latch[3] = VGA_PLANE(offset, 3);

        l0 ^= ccdat[cc][0];
        l1 ^= ccdat[cc][1];
        l2 ^= ccdat[cc][2];
        l3 ^= ccdat[cc][3];

        l0 &= ccdat[dc][0];
        l1 &= ccdat[dc][1];
        l2 &= ccdat[dc][2];
        l3 &= ccdat[dc][3];

        return ~(l0 | l1 | l2 | l3);
    }
    default:
        return 0;
    }
}

static UINT8 vga_mem_read_byte(UINT32 w)
{
    UINT32 offset;

    if (!vga_window_decodes(w)) return 0xFF;     /* §window-decode */

    /* VBE direct memory routing — bypass the VGA plane pipeline for
     * packed modes (8/15/16/24/32 bpp).  Read path.  In normal
     * operation A0000 access in VBE banked mode goes through EPT
     * direct (BANK remaps the page table — see vbe.c DISPI_INDEX_BANK
     * handler), so this branch only fires when EPT trapping is forced
     * on by some other condition (e.g. legacy planar regs still
     * trapping).  Bochs vga.cc:749 reference.
     *
     * ★The identity layout needs TWO terms and this one had one.  The reference
     * takes the linear arm only for `chain4 && (packed_chain4 || force_old_addr)`
     * (86Box svga_read_common / svga_write_common) — with chain-4 OFF the aperture
     * is NOT byte-linear no matter what the bpp says, it falls through to
     * chain-2/planar.  Same defect the Cirrus side had in cirrus_engine_owns_mode
     * (d570b4e), same fix: add the chain-4 term.  Real modes are unaffected — the
     * VBE mode set leaves SR04 = 0x0E (the fuzz's own p= column shows 0x0E on every
     * unperturbed svga row), so only a guest that clears chain-4 by hand reaches
     * the planar arm, which is exactly what the oracle does with it. */
    if (vs.vbe.enabled && vs.vbe.bpp != 4 && vs.sequencer.chain_four) {
        UINT32 vbe_offset = ((UINT32)vs.vbe.bank << 16) + w;
        if (vbe_offset >= vs.memsize) return 0;
        return vs.memory[vbe_offset];
    }

    /* Cirrus scaled read (86Box svga_read_common): fill the count-byte linear latch
     * from VRAM[base..+count), then return the selected-plane byte (read mode 0) or the
     * colour-compare result (read mode 1).  count = 8 with LATCH8 (GR0B bit3) else 4. */
    {
        UINT32 ashift = cirrus_scaled_ashift_read();
        if (ashift && w < 0x10000u) {
            UINT8  gr0b  = vs.cirrus.gr[0x0b];
            UINT32 base  = cir_scaled_vaddr(w, ashift);
            UINT32 count = (gr0b & 0x08) ? 8u : 4u;          /* FLAG_LATCH8 */
            for (UINT32 i = 0; i < count; i++)
                CIR_LATCH[i] = vs.memory[(base + i) & VGA_VRAM_MASK];

            if (!vs.graphics_ctrl.read_mode) {                /* read mode 0: one plane */
                UINT32 rp   = vs.graphics_ctrl.read_map_select & (count - 1);
                UINT32 rbase = base;
                /* ODD/EVEN read (GR05 bit4), the write path's counterpart.  Note
                 * what 86Box does NOT do here: the LATCH stays at the unshifted
                 * `addr << 2` and only the returned byte moves, so the latch this
                 * read leaves behind is the same either way (svga_read_common
                 * computes latch_addr before the branch chain). */
                if (ashift == 2u && vs.graphics_ctrl.odd_even) {
                    UINT32 ap    = w;
                    UINT32 cloff = (ap & 0x7fffu) + vs.cirrus.bank_base[(ap >> 15) & 1];
                    rp    = (vs.graphics_ctrl.read_map_select & 2u) | (cloff & 1u);
                    rbase = ((cloff & ~1u) << 2) & VGA_VRAM_MASK;
                }
                return vs.memory[(rbase + rp) & VGA_VRAM_MASK];
            }
            /* read mode 1: colour compare across the count latched planes */
            UINT8 temp = 0xFF;
            for (UINT8 pixel = 0; pixel < 8; pixel++)
                for (UINT32 pl = 0; pl < count; pl++)
                    if (vs.graphics_ctrl.color_dont_care & (1u << pl))
                        if (((CIR_LATCH[pl] >> pixel) & 1) !=
                            ((vs.graphics_ctrl.color_compare >> pixel) & 1))
                            temp = (UINT8)(temp & ~(1u << pixel));
            return temp;
        }
    }

    /* Address range filtering based on memory mapping mode.  RAW GR06 — see
     * §emm: the enhanced-mode override moves where the card ANSWERS, not how the
     * offset is decoded (86Box svga_decode_addr reads gdcreg[6] directly). */
    switch (vs.graphics_ctrl.memory_mapping) {
    case 1:     /* 0xA0000-0xAFFFF (64K) */
        if (w > 0xFFFF) return 0xFF;
        offset = w;
        break;
    case 2:     /* 0xB0000-0xB7FFF (32K mono) */
        if (w < 0x10000 || w > 0x17FFF) return 0xFF;
        offset = w & 0x7FFF;
        break;
    case 3:     /* 0xB8000-0xBFFFF (32K CGA) */
        if (w < 0x18000) return 0xFF;
        offset = w & 0x7FFF;
        break;
    default:    /* 0xA0000-0xBFFFF (128K) */
        offset = w;
        break;
    }

    /* §aperture-bank — the card's bank displacement, modes 0/1 only (vbe.c). */
    if (vs.graphics_ctrl.memory_mapping <= 1)
        offset += s3_aperture_bank_offset();

    /* Chain-4: LINEAR, because the untrapped path physically is.
     *
     * §one-representation.  In chain-4 the aperture is normally EPT-direct, so
     * a guest byte at A0000+n lands at vs.memory[n] — the hardware wrote it
     * there, we had no say.  The renderer reads it back linearly.  If the
     * trapped path instead scattered the same byte into a plane-separated
     * layout (offset&~3) + (offset%4)*65536, then WHETHER WE HAPPENED TO TRAP
     * would decide what the screen shows: forcing the trap on turned a clean
     * Windows desktop into a 4-column tiling, one column per plane.  Trapping
     * is an observation mechanism; it must not be visible to the guest.
     *
     * 86Box has the same invariant from the other side — it traps everything
     * and every reader shares one plane-interleaved array (vid_svga.c
     * svga_write_common chain-4 branch).  It can choose interleaved because it
     * never lets the CPU write VRAM directly; we cannot, so for the modes we
     * map direct the shared representation is the linear one. */
    if (vs.sequencer.chain_four) {
        UINT32 loff = vs.cirrus.active ? cir_scaled_vaddr(w, 0) : offset;
        /* §chain4-latch — a chain-4 read LOADS THE LATCHES, exactly as every
         * other read path does.  86Box's chain-4 arm of svga_read_common ends
         *
         *     latch_addr = (addr & vram_mask) & ~3;
         *     for (i = 0; i < count; i++) latch.b[i] = vram[latch_addr | i];
         *     return vram[addr & vram_mask];
         *
         * — the four (eight with FLAG_LATCH8) bytes of the containing dword,
         * NOT the returned byte.  We returned the byte and left the latches at
         * whatever the last non-chain-4 read had put there.
         *
         * WHY IT MATTERS beyond a register value: the latches are the source
         * operand of every masked write.  Write mode 1 copies them outright,
         * and write mode 0 fills the bits the bitmask clears from them — so a
         * guest doing the standard read-modify-write (read to load, then write
         * with a mask) gets the PREVIOUS location's bytes in the untouched
         * bits: an XOR draw becomes an XOR erase.
         *
         * The Cirrus scaled path above keeps its own 8-byte latch window
         * (CIR_LATCH) and is unaffected; this arm is the one that had none. */
        {
            UINT32 lbase = (loff & VGA_VRAM_MASK) & ~3u;
            for (UINT32 i = 0; i < 4u; i++)
                vs.graphics_ctrl.latch[i] = vs.memory[(lbase + i) & VGA_VRAM_MASK];
        }
        return vs.memory[loff & VGA_VRAM_MASK];
    }

    /* §chain2, read half — odd/even CPU addressing (GR05 bit4).
     * 86Box svga_read_common (vid_svga.c:2130):
     *     readplane = (readplane & 2) | (addr & 1);  addr &= ~1;
     * i.e. the low CPU address bit picks between the two planes of a pair and the
     * plane offset loses it, so an even address reads plane 0/2 and an odd one
     * plane 1/3 of the SAME plane offset.  This is the CPU side only — scan-out
     * never sees it.
     *
     * The LATCHES stay at the untransformed offset: the reference computes
     * latch_addr BEFORE the whole branch chain, so what a read leaves behind for
     * the next masked write does not move (the Cirrus scaled path above notes the
     * same thing). */
    return vga_read_planar(offset);
}

/* No dirty marking here (Bochs marks a tile per written byte): the renderers redraw whole frames. */

/* ================================================================== */
/* Memory write                                                        */
/* ================================================================== */

/* One plane of the write-mode 0-3 pipeline (Bochs vga.cc mem_write).  The
 * arithmetic is the reference's, per plane: it depends only on THIS plane's
 * latch plus the shared inputs (CPU value already rotated, GR8 bitmask — for
 * mode 3 already ANDed with the value — GR0 set/reset, GR1 enable).  `bit` is
 * the plane's select bit (1 << plane). */
static inline __attribute__((always_inline)) UINT8 vga_wm_plane(UINT8 wm, UINT8 rop, UINT8 bit, UINT8 value,
                                 UINT8 bitmask, UINT8 set_reset, UINT8 esr, UINT8 latch)
{
    UINT8 nv;
    switch (wm) {
    case 0: /* Write mode 0: rotate, set/reset, raster op, bitmask */
        nv = latch & ~bitmask;
        switch (rop) {
        case 0:  nv |= (esr & bit) ? ((set_reset & bit) ? bitmask : 0)
                                   : (value & bitmask);                             break;
        case 1:  nv |= (esr & bit) ? ((set_reset & bit) ? (latch & bitmask) : 0)
                                   : ((value & latch) & bitmask);                   break;
        case 2:  nv |= (esr & bit) ? ((set_reset & bit) ? bitmask : (latch & bitmask))
                                   : ((value | latch) & bitmask);                   break;
        default: nv |= (esr & bit) ? ((set_reset & bit) ? (~latch & bitmask) : (latch & bitmask))
                                   : ((value ^ latch) & bitmask);                   break;
        }
        return nv;
    case 1: /* Write mode 1: copy latches directly */
        return latch;
    case 2: /* Write mode 2: CPU value bits select plane colors */
        nv = latch & ~bitmask;
        switch (rop) {
        case 0:  nv |= (value & bit) ? bitmask : 0;                                 break;
        case 1:  nv |= (value & bit) ? (latch & bitmask) : 0;                       break;
        case 2:  nv |= (value & bit) ? bitmask : (latch & bitmask);                 break;
        default: nv |= (value & bit) ? (~latch & bitmask) : (latch & bitmask);      break;
        }
        return nv;
    default: /* Write mode 3: rotate + AND bitmask + set/reset (value == bitmask here) */
        nv = latch & ~bitmask;
        switch (rop) {
        case 0:  nv |= (set_reset & bit) ? value : 0;                               break;
        case 1:  nv |= ((set_reset & bit) ? value : 0) & latch;                     break;
        case 2:  nv |= ((set_reset & bit) ? value : 0) | latch;                     break;
        default: nv |= ((set_reset & bit) ? value : 0) ^ latch;                     break;
        }
        return nv;
    }
}

/* Byte-level VGA write — full plane / raster-op / bitmask pipeline.
 * Public vga_mem_write() loops over `size` bytes. */
/* §tvga — 쓰기 파이프라인의 «평면» 몫 (odd/even 마스크 · 쓰기 모드 0~3 · 평면 저장 · 글꼴 추적).  `vga_mem_write_byte` 와
 *   텍스트 짧은 길이 같은 코드를 부른다. */
static inline __attribute__((always_inline)) void vga_write_planar(UINT32 offset, UINT8 value)
{
    UINT8 wmask = vs.sequencer.map_mask;
    if (!vs.sequencer.odd_even) {
        wmask &= (UINT8)(0x05u << (offset & 1u));
        offset &= ~1u;
    }

    /* ---- Write-mode pipeline, per plane ----
     * The shared inputs are prepared once (data rotate for modes 0/3, the
     * mode-3 `bitmask &= value`); each plane's byte is then vga_wm_plane() of
     * its own latch.  The store below is gated by wmask, so a plane outside
     * wmask is never observable — only enabled planes are computed.  (The old
     * all-four loop was ~20 % of this function on the S3 cards: Doom's mode-Y
     * copy enables one plane per pass.)  Mode >3 cannot occur (GR5 & 3). */
    const UINT8 wm        = vs.graphics_ctrl.write_mode;
    const UINT8 rop       = vs.graphics_ctrl.raster_op;
    const UINT8 set_reset = vs.graphics_ctrl.set_reset;
    const UINT8 esr       = vs.graphics_ctrl.enable_set_reset;
    UINT8       bitmask   = vs.graphics_ctrl.bitmask;
    if (wm > 3) return;
    if ((wm == 0 || wm == 3) && vs.graphics_ctrl.data_rotate)
        value = (UINT8)((value >> vs.graphics_ctrl.data_rotate) |
                        (value << (8 - vs.graphics_ctrl.data_rotate)));
    if (wm == 3) { bitmask &= value; value = bitmask; }

    /* Write to planes according to the effective mask (map_mask, split by the low
     * address bit when chain-2 is on — see §chain2 above) */
    if (wmask & 0x0F) {
        if (wmask & 0x01)
            VGA_PLANE(offset, 0) = vga_wm_plane(wm, rop, 0x01, value, bitmask, set_reset, esr,
                                                vs.graphics_ctrl.latch[0]);
        if (wmask & 0x02)
            VGA_PLANE(offset, 1) = vga_wm_plane(wm, rop, 0x02, value, bitmask, set_reset, esr,
                                                vs.graphics_ctrl.latch[1]);
        if (wmask & 0x04) {
            UINT8 nv2 = vga_wm_plane(wm, rop, 0x04, value, bitmask, set_reset, esr,
                                     vs.graphics_ctrl.latch[2]);
            VGA_PLANE(offset, 2) = nv2;
            /* Track charmap (font) updates in plane 2 */
            if ((offset & 0xE000) == vs.charmap_address) {
                UINT16 cm_off = offset & 0x1FFF;
                vs.vga_charmap[cm_off] = nv2;
            }
        }
        if (wmask & 0x08)
            VGA_PLANE(offset, 3) = vga_wm_plane(wm, rop, 0x08, value, bitmask, set_reset, esr,
                                                vs.graphics_ctrl.latch[3]);
    }
}

static void vga_mem_write_byte(UINT32 w, UINT8 value)
{
    UINT32 offset;

    if (!vga_window_decodes(w)) return;          /* §window-decode */

    /* VBE direct memory routing — write path.  In practice A0000
     * writes in VBE banked mode are EPT-direct (see vbe.c BANK
     * handler), so this branch is only the trap-fallback path for the
     * rare case the legacy trap stays armed.  LFB-enabled write to
     * A0000 is silently dropped (Bochs vga.cc:783-784).
     * The chain-4 term is the identity condition's missing half — see the read
     * side above for the reference branch it mirrors. */
    if (vs.vbe.enabled && vs.vbe.bpp != 4 && vs.sequencer.chain_four) {
        if (vs.vbe.lfb_enabled) return;
        UINT32 vbe_offset = ((UINT32)vs.vbe.bank << 16) + w;
        if (vbe_offset < vs.memsize) {
            vs.memory[vbe_offset] = value;
        }
        return;
    }

    /* Cirrus scaled write (faithful port of 86Box svga_write_common): the standard VGA
     * write-mode pipeline (set/reset, rotate, ALU function, bit mask, latch) runs over
     * `count` consecutive VRAM bytes at the scaled base, gated by the plane write-mask.
     * count = 8 with LATCH8 (GR0B bit3) else 4.  The mask is the full 8-bit SEQ2 in
     * ADDR_BY8 mode (bit order 0x80>>i under EXT_WRITE), otherwise the 4-bit map_mask
     * (1<<i).  This is the window-move-scatter fix and the general scaled draw path. */
    {
        /* Gate on the callee's own first test so the S3 cards skip the call. */
        UINT32 ashift = vs.cirrus.active ? cirrus_scaled_ashift_write() : 0u;
        if (ashift && w < 0x10000u) {
            UINT8   gr0b    = vs.cirrus.gr[0x0b];
            UINT32  base    = cir_scaled_vaddr(w, ashift);
            if (vram_watch_hit(base))          /* §vram-watch (cirrus_gd54xx.c) */
                serial_printf("[vramw] legacy-scaled gpa=%x -> vram=%x ashift=%d wm=%d "
                              "gr05=%02x gr0b=%02x\n",
                              (UINT64)(0xA0000u + w), (UINT64)base, (UINT64)ashift,
                              (UINT64)vs.graphics_ctrl.write_mode,
                              (UINT64)vs.cirrus.gr[0x05], (UINT64)gr0b);
            UINT32  count   = (gr0b & 0x08) ? 8u : 4u;                 /* FLAG_LATCH8 */
            BOOLEAN ext_by8 = (gr0b & 0x04) && (gr0b & 0x02);          /* EXT_WRITE && ADDR_BY8 */
            UINT8   wmask   = (gr0b & 0x02) ? vs.sequencer.seq2_raw
                                           : vs.sequencer.map_mask;
            /* ODD/EVEN (chain-2).  86Box tests it BETWEEN the chain-4 branches and
             * the plain `addr <<= 2`, and our scale number had no room for a case
             * that changes the MASK as well as the address: SR04 bit2 clear halves
             * the address and splits the plane mask by the low address bit
             * (svga_write_common: `writemask2 &= 0x5 << (addr & 1); addr &= ~1`).
             * Without it we wrote every 4th VRAM byte where the card writes every
             * 8th — measured on vgacase 15 as 64000 painted pixels against the
             * oracle's 32000, at the right colour and the wrong places.  Only the
             * ×4 (chain-4 off) scale can reach it; ADDR_BY8/BY16 come first. */
            if (ashift == 2u && !vs.sequencer.odd_even) {
                UINT32 ap    = w;
                UINT32 cloff = (ap & 0x7fffu) + vs.cirrus.bank_base[(ap >> 15) & 1];
                wmask = (UINT8)(wmask & (0x05u << (cloff & 1u)));
                base  = ((cloff & ~1u) << 2) & VGA_VRAM_MASK;
            }
            UINT8   gr3     = (UINT8)(vs.graphics_ctrl.data_rotate
                                     | (vs.graphics_ctrl.raster_op << 3));
            UINT8   bm      = vs.graphics_ctrl.bitmask;                /* gdcreg[8] */
            UINT8   val     = value;
            UINT8   vall[8];
            UINT32  i;
            /* Cirrus disables VGA set/reset in packed SVGA mode (86Box vid_cl54xx.c:853
             * set_reset_disabled = SR07 & BPP_SVGA).  We are always packed here (the
             * scale gate requires SR07 bit0), so set/reset is disabled → the write-mode
             * 0/2 fast path is taken even when enable_set_reset (GR1) is nonzero. */
            BOOLEAN srd = cirrus_has_mmio() && (vs.cirrus.sr[0x07] & 0x01) != 0;   /* 5429+ only (86Box) */
            #define CIR_PLANE_ON(i) (ext_by8 ? (wmask & (0x80u >> (i))) : (wmask & (1u << (i))))

            /* Cirrus extended write modes 4/5 = colour expand (86Box gd54xx_write_modes45).
             * These are overloaded onto GR5 bits 0-2 when EXT_WRITE (GR0B bit2) is set —
             * our GR5 decode masks write_mode to 0-3, so read the effective mode from the
             * raw GR5 here.  The CPU byte is an 8-pixel MSB-first bitmap: fg = GR1, bg =
             * GR0 (Cirrus overloads VGA set/reset as the 8-bit fg/bg colours), SEQ2 the
             * per-pixel enable.  wm4 = transparent (0-bits leave VRAM), wm5 = opaque
             * (0-bits -> bg).  8bpp expand is always ×8 (the else ×4 + the modes45 ×2),
             * so the base is cloff<<3 regardless of the outer ashift. */
            {
                UINT8 ewm = (gr0b & 0x04) ? (vs.cirrus.gr[0x05] & 7)
                                          : (vs.cirrus.gr[0x05] & 3);
                if ((ewm == 4 || ewm == 5) && (gr0b & 0x10)) {
                    /* ADDR_BY16 (86Box gd54xx_write_modes45 FLAG_ADDR_BY16): 16 bpp
                     * expand — ×16, two bytes a pixel, fg = GR11:GR01, bg = GR10:GR00. */
                    UINT32 xb = cir_scaled_vaddr(w, 4);
                    UINT8  m  = vs.sequencer.seq2_raw;
                    for (i = 0; i < 8; i++) {
                        UINT8 bit = (UINT8)(0x80u >> i);
                        BOOLEAN on = (ewm == 4) ? ((val & m & bit) != 0) : ((m & bit) != 0);
                        if (!on) continue;
                        BOOLEAN f = (ewm == 4) || (val & bit);
                        vs.memory[(xb + 2u * i)      & VGA_VRAM_MASK] = f ? vs.cirrus.gr[0x01] : vs.cirrus.gr[0x00];
                        vs.memory[(xb + 2u * i + 1u) & VGA_VRAM_MASK] = f ? vs.cirrus.gr[0x11] : vs.cirrus.gr[0x10];
                    }
                    return;
                }
                if (ewm == 4 || ewm == 5) {
                    UINT32 xb = cir_scaled_vaddr(w, 3);
                    if (vram_watch_hit(xb))     /* §vram-watch (cirrus_gd54xx.c) */
                        serial_printf("[vramw] legacy-wm45 gpa=%x -> vram=%x ewm=%d val=%02x "
                                      "fg=%02x bg=%02x seq2=%02x gr0b=%02x ashift=%d\n",
                                      (UINT64)(0xA0000u + w), (UINT64)xb, (UINT64)ewm, (UINT64)val,
                                      (UINT64)vs.cirrus.gr[0x01], (UINT64)vs.cirrus.gr[0x00],
                                      (UINT64)vs.sequencer.seq2_raw, (UINT64)gr0b,
                                      (UINT64)ashift);
                    UINT8  fg = vs.cirrus.gr[0x01];
                    UINT8  bg = vs.cirrus.gr[0x00];
                    UINT8  m  = vs.sequencer.seq2_raw;
                    for (i = 0; i < 8; i++) {
                        UINT8 bit = (UINT8)(0x80u >> i);
                        if (ewm == 4) {
                            if (val & m & bit) vs.memory[(xb + i) & VGA_VRAM_MASK] = fg;
                        } else {
                            if (m & bit)
                                vs.memory[(xb + i) & VGA_VRAM_MASK] = (val & bit) ? fg : bg;
                        }
                    }
                    return;
                }
            }

            switch (vs.graphics_ctrl.write_mode) {
            case 0:
                val = (UINT8)((val >> (gr3 & 7)) | (val << (8 - (gr3 & 7))));
                if (bm == 0xFF && !(gr3 & 0x18) && (!vs.graphics_ctrl.enable_set_reset || srd)) {
                    for (i = 0; i < count; i++)
                        if (CIR_PLANE_ON(i)) vs.memory[(base + i) & VGA_VRAM_MASK] = val;
                    return;
                }
                for (i = 0; i < count; i++)
                    vall[i] = (vs.graphics_ctrl.enable_set_reset & (1u << i))
                              ? (UINT8)(!!(vs.graphics_ctrl.set_reset & (1u << i)) * 0xFF)
                              : val;
                break;
            case 1:                                                   /* latch block copy */
                for (i = 0; i < count; i++)
                    if (CIR_PLANE_ON(i)) vs.memory[(base + i) & VGA_VRAM_MASK] = CIR_LATCH[i];
                return;
            case 2:
                for (i = 0; i < count; i++)
                    vall[i] = (UINT8)(!!(val & (1u << i)) * 0xFF);
                if (!(gr3 & 0x18) && (!vs.graphics_ctrl.enable_set_reset || srd)) {
                    for (i = 0; i < count; i++)
                        if (CIR_PLANE_ON(i))
                            vs.memory[(base + i) & VGA_VRAM_MASK] =
                                (vall[i] & bm) | (CIR_LATCH[i] & ~bm);
                    return;
                }
                break;
            case 3:
                val = (UINT8)((val >> (gr3 & 7)) | (val << (8 - (gr3 & 7))));
                bm  = (UINT8)(bm & val);                               /* gdcreg[8] &= val */
                for (i = 0; i < count; i++)
                    vall[i] = (UINT8)(!!(vs.graphics_ctrl.set_reset & (1u << i)) * 0xFF);
                break;
            default:
                return;
            }

            /* ALU function stage (86Box gdcreg[3] & 0x18) */
            for (i = 0; i < count; i++) {
                if (!CIR_PLANE_ON(i)) continue;
                UINT8 l = CIR_LATCH[i], out;
                switch (gr3 & 0x18) {
                case 0x00: out = (UINT8)((vall[i] & bm) | (l & ~bm)); break;  /* Set  */
                case 0x08: out = (UINT8)((vall[i] | ~bm) & l);        break;  /* AND  */
                case 0x10: out = (UINT8)((vall[i] & bm) | l);         break;  /* OR   */
                default:   out = (UINT8)((vall[i] & bm) ^ l);         break;  /* XOR  */
                }
                vs.memory[(base + i) & VGA_VRAM_MASK] = out;
            }
            #undef CIR_PLANE_ON
            return;
        }
    }

    /* Address range filtering.  RAW GR06 — see §emm. */
    switch (vs.graphics_ctrl.memory_mapping) {
    case 1:     /* 0xA0000-0xAFFFF */
        if (w > 0xFFFF) return;
        offset = w;
        break;
    case 2:     /* 0xB0000-0xB7FFF */
        if (w < 0x10000 || w > 0x17FFF) return;
        offset = w - 0x10000;
        break;
    case 3:     /* 0xB8000-0xBFFFF */
        if (w < 0x18000 || w > 0x1FFFF) return;
        offset = w - 0x18000;
        break;
    default:    /* 0xA0000-0xBFFFF */
        if (w > 0x1FFFF) return;
        offset = w;
        break;
    }

    /* §aperture-bank — the card's bank displacement, modes 0/1 only (vbe.c). */
    if (vs.graphics_ctrl.memory_mapping <= 1)
        offset += s3_aperture_bank_offset();

    /* §one-representation — the CGA window (GR06 map 3, 0xB8000) used to get
     * a LINEAR byte store of its own here.  The reference has no such case:
     * svga_decode_addr subtracts the window base on the way in (map 3 does
     * `addr -= 0x18000`, vid_svga.c:1859) and the ordinary datapath then
     * stores it — which for a CGA mode is the chain-2 branch, planes 0/2 on
     * an even address and 1/3 on an odd one.  Our linear store put those
     * bytes somewhere no reader looks now that the scan-out fetches four
     * consecutive bytes of the one array, so the special case went with the
     * layout that justified it. */

    /* Chain-4 — LINEAR, matching the untrapped path (§one-representation,
     * see the read side for why this is not a choice).
     *
     * ★NOT GATED ON GR06 BIT 0.  It was, and that made the write path
     * asymmetric with the read path fifty lines up, which takes this arm on
     * `chain_four` alone.  Upstream has no text/graphics term either — the
     * chain-4 arm of svga_write_common is
     * `(chain4 && (packed_chain4 || force_old_addr)) || fb_only`, and gdcreg[6]
     * bit 0 appears in that function only to set `fullchange` (vid_svga.c:1951).
     * Alphanumeric is a SCAN-OUT property; it does not rewire the CPU datapath.
     *
     * MEASURED (vgafuzz-trio64 case 01C, and the reason this was worth chasing):
     * the case turns chain-4 ON in a TEXT mode (SR04=0x0F, GR06=0x0E), which no
     * ordinary mode does — mode 3 leaves SR04=0x03.  With the gate we stored the
     * fill through the planar/chain-2 pipeline and read it back linearly, so the
     * bytes landed one plane away from where the scan-out looks: the oracle's
     * fill overwrote the CHARACTER cells of the console line while ours
     * overwrote the ATTRIBUTE cells (its backgrounds went colour, the oracle's
     * stayed black).  ★`rb` AGREED on both axes throughout — the aperture read
     * is the mirror of the aperture write, so a split datapath hides itself in
     * that channel and only the picture shows it
     * ([[feedback_readback_agreement_is_not_write_path_innocence]]). */
    if (vs.sequencer.chain_four) {
        UINT32 loff = vs.cirrus.active ? cir_scaled_vaddr(w, 0) : offset;
        if (g_vram_watch_on && vram_watch_hit(loff & VGA_VRAM_MASK))  /* §vram-watch */
            serial_printf("[vramw] legacy-chain4 gpa=%x -> vram=%x val=%02x gr09=%02x "
                          "gr0a=%02x gr0b=%02x bank0=%x bank1=%x\n",
                          (UINT64)(0xA0000u + w), (UINT64)(loff & VGA_VRAM_MASK), (UINT64)value,
                          (UINT64)vs.cirrus.gr[0x09], (UINT64)vs.cirrus.gr[0x0a],
                          (UINT64)vs.cirrus.gr[0x0b],
                          (UINT64)vs.cirrus.bank_base[0], (UINT64)vs.cirrus.bank_base[1]);
        vs.memory[loff & VGA_VRAM_MASK] = value;
        return;
    }

    /* ---- Planar write modes (standard VGA pipeline) ---- */


    /* §chain2, write half — odd/even CPU addressing (SR04 bit2 CLEAR selects it).
     * 86Box svga_write_common (vid_svga.c:1935):
     *     writemask2 &= 0x5 << (addr & 1);  addr &= ~1;
     * an even CPU address reaches planes 0/2, an odd one planes 1/3, and both land
     * at the same plane offset.  Text mode is the everyday case: the character
     * goes to plane 0 and its attribute to plane 1 of one cell.
     *
     * This whole layer used to be missing, and the fuzz named it exactly: of 500
     * cases the 61 whose readback disagreed with the oracle were PRECISELY those
     * with `chain2_write != chain2_read` inside a live 0xA0000 window and not
     * chain-4 (61/61, no false positive).  With both halves in the same state the
     * datapath is symmetric and the absence cancels out, which is why every
     * normal mode looked fine — text sets both (SR04 bit2 clear + GR05 bit4), a
     * font load clears both (SR04=0x07, GR05=0x00). */
    vga_write_planar(offset, value);
}

/* ================================================================== */
/* Public size-aware entry points                                      */
/* ================================================================== */

/* Loop over `size` bytes — VGA's plane / latch / raster-op pipeline is
 * inherently per-byte (each address has its own offset within the plane
 * window), so a wider access decomposes naturally.  Latches advance on
 * each byte, matching real-hardware behaviour for word/dword accesses
 * via word-mode CPU instructions. */
/* ★★§tvga (12-11 · 대조 벤치 J2) — 텍스트 모드 (odd/even · B0000/B8000 창) 의 짧은 길.
 *   텍스트 VRAM 원소 하나가 매번 창 판정 (S3 창 꺼짐 · PCI/MISC 디코드 · GR06 범위 · SR4 한계) · Cirrus · VBE · chain-4 갈래를
 *   다시 지났다 — 답은 레지스터가 바뀌기 전까지 같다 (DOS TopBench JIT 링 0 표본의 ~90 % 가 이 바이트 경로).
 *   · 문 (굳힘) = `vga_mem_ept_update` 끝: Cirrus 아님 · chain-4 끔 · GR06 맵 2/3 · 창 살아 있음 · 확장 매핑 아님 → 허용 w 범위
 *     [lo, hi) (SR4 한계 포함) 와 평면 오프셋 기준.  그 입력 (SR04 · GR06 · MISC b1 · PCI 명령 · S3 CR · Trio setup) 을 쓰는
 *     자리는 모두 `vga_mem_ept_update` 를 부른다 (§uvga 와 같은 불변식).
 *   · 원소 = `vga_read_planar` / `vga_write_planar` — 지금 길의 뒷부분 «그 코드» 다 (읽기 모드 · 쓰기 모드 · 래치 · 글꼴 추적 그대로).
 *   · 추적기 (§vgatr · §bankwin) 가 켜진 판은 옛 길.
 *   노브 VGA_FASTTEXT: 1 (기본) 켬 · 0 옛 길 · 2 자가 검사 (바이트마다 옛 길과 반환값 · 래치 · VRAM · 글꼴 표 대조). */
static int     g_tvga_mode = -1;
static BOOLEAN g_tvga_live;
static UINT32  g_tvga_lo, g_tvga_hi, g_tvga_base;
static UINT64  g_tvga_checked, g_tvga_mism;
static inline BOOLEAN tvga_in(UINT32 w, UINT32 size)
{
    return g_tvga_live && w >= g_tvga_lo && w + size <= g_tvga_hi && !g_vgatr_on && g_bankwin_on == 0;
}
static void tvga_mism(const char *what, UINT32 w, UINT32 a, UINT32 b)
{
    if (g_tvga_mism++ < 16)
        serial_printf("[vga-tvga] ★불일치 %a w=%x 짧은=%x 옛=%x (sr04 odd_even=%d gr05 oe=%d rm=%d wm=%d map=%u mask=%x)\n",
                      what, (UINT64)w, (UINT64)a, (UINT64)b, (UINT64)vs.sequencer.odd_even, (UINT64)vs.graphics_ctrl.odd_even,
                      (UINT64)vs.graphics_ctrl.read_mode, (UINT64)vs.graphics_ctrl.write_mode,
                      (UINT64)vs.graphics_ctrl.memory_mapping, (UINT64)vs.sequencer.map_mask);
}
static UINT8 vga_mem_read_byte(UINT32 w);
static void  vga_mem_write_byte(UINT32 w, UINT8 value);
static UINT8 tvga_read_byte(UINT32 w)
{
    const UINT32 off = w - g_tvga_base;
    if (__builtin_expect(g_tvga_mode != 2, 1)) return vga_read_planar(off);
    UINT8 l0[4], lf[4];
    memcpy(l0, vs.graphics_ctrl.latch, 4);
    UINT8 f = vga_read_planar(off);
    memcpy(lf, vs.graphics_ctrl.latch, 4); memcpy(vs.graphics_ctrl.latch, l0, 4);
    UINT8 r = vga_mem_read_byte(w);
    g_tvga_checked++;
    if (f != r) tvga_mism("읽기값", w, f, r);
    if (memcmp(lf, vs.graphics_ctrl.latch, 4)) { UINT32 a, b; memcpy(&a, lf, 4); memcpy(&b, vs.graphics_ctrl.latch, 4); tvga_mism("래치", w, a, b); }
    if ((g_tvga_checked & 0xFFFFFu) == 0)
        serial_printf("[vga-tvga] 자가 검사 %d 바이트 · 불일치 %d\n", (UINT64)g_tvga_checked, (UINT64)g_tvga_mism);
    return r;
}
static void tvga_write_byte(UINT32 w, UINT8 value)
{
    const UINT32 off = w - g_tvga_base;
    if (__builtin_expect(g_tvga_mode != 2, 1)) { vga_write_planar(off, value); return; }
    /* 자가 검사 — 짧은 길로 쓰고 결과를 떠 둔 뒤 되돌리고, 옛 길로 다시 써서 맞댄다 (평면 오프셋 off · off&~1 둘 · 글꼴 표 칸) */
    UINT8 *p0 = &VGA_PLANE(off, 0), *p1 = &VGA_PLANE(off & ~1u, 0);
    UINT8 *cm = &vs.vga_charmap[off & 0x1FFFu], *cm1 = &vs.vga_charmap[(off & ~1u) & 0x1FFFu];
    UINT8 b0[4], b1[4], bc = *cm, bc1 = *cm1, f0[4], f1[4], fc, fc1;
    memcpy(b0, p0, 4); memcpy(b1, p1, 4);
    vga_write_planar(off, value);
    memcpy(f0, p0, 4); memcpy(f1, p1, 4); fc = *cm; fc1 = *cm1;
    memcpy(p1, b1, 4); memcpy(p0, b0, 4); *cm1 = bc1; *cm = bc;
    vga_mem_write_byte(w, value);
    g_tvga_checked++;
    if (memcmp(f0, p0, 4) || memcmp(f1, p1, 4)) { UINT32 a, b; memcpy(&a, f1, 4); memcpy(&b, p1, 4); tvga_mism("VRAM", w, a, b); }
    if (fc != *cm || fc1 != *cm1) tvga_mism("글꼴", w, fc, *cm);
    if ((g_tvga_checked & 0xFFFFFu) == 0)
        serial_printf("[vga-tvga] 자가 검사 %d 바이트 · 불일치 %d\n", (UINT64)g_tvga_checked, (UINT64)g_tvga_mism);
}

JIT_ABI UINT32 vga_mem_read(void *ctx, UINT32 w, UINT32 size)
{
    UINT32 v = 0;
    if (tvga_in(w, size)) {                        /* §tvga */
        for (UINT32 i = 0; i < size; i++) v |= (UINT32)tvga_read_byte(w + i) << (i * 8);
        return v;
    }
    if (g_bankwin_on < 0) (void)bankwin_armed();   /* §bankwin-arm: 접근당 1회 비교 */
    g_win_live = (INT8)vga_window_live_now();      /* §win-live */
    for (UINT32 i = 0; i < size; i++)
        { UINT8 rb = vga_mem_read_byte(w + i);
          if (g_bankwin_on > 0) bankwin_rec(0xA0000u + w + i, rb, 0);   /* §bankwin-arm */
          v |= (UINT32)rb << (i * 8); }
    g_win_live = -1;
    return v;
}

JIT_ABI void vga_mem_write(void *ctx, UINT32 w, UINT32 value, UINT32 size)
{
    if (tvga_in(w, size)) {                        /* §tvga */
        for (UINT32 i = 0; i < size; i++) tvga_write_byte(w + i, (UINT8)(value >> (i * 8)));
        return;
    }
    if (g_bankwin_on < 0) (void)bankwin_armed();   /* §bankwin-arm: 접근당 1회 비교 */
    /* Recorder: classify the write by the register tuple in force right now
     * (vga_trace.h) — the class, not the byte, is what a scenario replays. */
    if (g_vgatr_on) vgatr_vramw(0xA0000u + w, size);

    g_win_live = (INT8)vga_window_live_now();      /* §win-live */
    for (UINT32 i = 0; i < size; i++)
        { UINT8 wb = (UINT8)(value >> (i * 8));
          if (g_bankwin_on > 0) bankwin_rec(0xA0000u + w + i, wb, 1);   /* §bankwin-arm */
          vga_mem_write_byte(w + i, wb); }
    g_win_live = -1;
}

/* §uvga — 언체인드 평면 모드(chain-4 끔 · odd/even 끔 · 창 A0000)의 원소 쓰기, DOSBox 모양.
 *   DOSBox Staging vga_memory.cpp `VGA_UnchainedVGA_Handler` + `ModeOperation`/`RasterOp`: 평면 넷이 한 오프셋에 인터리브된
 *   32 비트 워드(`vga_plane_addr` 의 `(off<<2)|plane`)라서, 쓰기 모드 0~3 · ROP · 비트마스크 · set/reset · 맵 마스크를
 *   바이트마다 «평면 넷을 한꺼번에» 한 번의 읽고-고치고-쓰기로 한다.
 *   뜻은 `vga_mem_write_byte` 의 평면 갈래 그대로다 (`vga_wm_plane` 의 네 모드 × 네 ROP 를 평면별로 펼친 것과 비트가 같다).
 *   두 층을 미리 굳힌다 (DOSBox 도 같다):
 *     · 파이프라인 입력 (`g_uw`) — SR02 · GR00/01/03/05/08 을 쓰는 자리가 `vga_wpipe_recalc` 로 32 비트로 펼친다.
 *     · 창 (`g_uvga_live` · `g_uvga_bank`) — `vga_mem_ept_update` 가 정한다.  그 입력(SR04 · GR06 · S3 CR31/3A/35/51/6A ·
 *       CR53/58/59/5A · advfunc)을 바꾸는 자리는 모두 `vga_mem_ept_update` 를 부른다.  이 함수는 맨 앞에서 live 를 내리고
 *       (일찍 빠지는 갈래가 있다) 끝에서만 다시 세운다.
 *   접근마다 보는 것은 live · 트레이서 둘 · 창 끝 뿐이다.  어긋나면 그 접근 전체를 일반 길로 넘긴다.
 *   노브 VGA_FASTWRITE (Cirrus 와 같은 노브): 1(기본) 켬 · 0 옛 길 · 2 자가 검사 (바이트마다 옛 길과 워드 대조). */
static int g_uvga_mode = -1;
static UINT64 g_uvga_checked, g_uvga_mism;
static BOOLEAN g_uvga_live;                              /* 창이 언체인드 평면 A0000 이고 짧은 길이 켜졌다 */
static UINT32  g_uvga_bank;                              /* §aperture-bank — 평면 뱅크 변위 (굳힘) */
static struct {
    UINT32 fmap, fbm, fnesr, fesr_sr, fsr;               /* 32 비트로 펼친 맵 마스크 · 비트마스크 · ~set/reset 허용 · 허용&값 · set/reset */
    UINT8  wm, rop, rot, wmask;
} g_uw;
static inline UINT32 uvga_fill(UINT32 n)                  /* 비트 i → 평면 i 바이트 0xFF (DOSBox FillTable) */
{
    return ((n & 1u) ? 0x000000FFu : 0u) | ((n & 2u) ? 0x0000FF00u : 0u)
         | ((n & 4u) ? 0x00FF0000u : 0u) | ((n & 8u) ? 0xFF000000u : 0u);
}
void vga_wpipe_recalc(void)
{
    g_uw.wmask   = vs.sequencer.map_mask & 0x0Fu;
    g_uw.fmap    = uvga_fill(g_uw.wmask);
    g_uw.fbm     = (UINT32)vs.graphics_ctrl.bitmask * 0x01010101u;
    g_uw.fsr     = uvga_fill(vs.graphics_ctrl.set_reset);
    g_uw.fnesr   = ~uvga_fill(vs.graphics_ctrl.enable_set_reset);
    g_uw.fesr_sr = ~g_uw.fnesr & g_uw.fsr;
    g_uw.wm      = vs.graphics_ctrl.write_mode & 3u;
    g_uw.rop     = vs.graphics_ctrl.raster_op & 3u;
    g_uw.rot     = vs.graphics_ctrl.data_rotate & 7u;
}
static inline UINT32 uvga_rop(UINT32 rop, UINT32 in, UINT32 m, UINT32 latch)
{
    switch (rop) {
    case 0:  return (in & m) | (latch & ~m);                /* 없음 */
    case 1:  return (in | ~m) & latch;                      /* AND */
    case 2:  return (in & m) | latch;                       /* OR  */
    default: return (in & m) ^ latch;                       /* XOR */
    }
}
JIT_ABI static void vga_mem_write_uvga(void *ctx, UINT32 w, UINT32 value, UINT32 size)
{
    if (__builtin_expect(!g_uvga_live | (g_vgatr_on != 0) | (g_bankwin_on != 0) | (w + size > 0x10000u), 0)) {
        vga_mem_write(ctx, w, value, size);
        return;
    }
    const UINT32 offset = w + g_uvga_bank;
    const UINT32 fmap = g_uw.fmap, fbm = g_uw.fbm, rot = g_uw.rot, wm = g_uw.wm, rop = g_uw.rop;
    UINT32 latch;
    memcpy(&latch, vs.graphics_ctrl.latch, 4);
    for (UINT32 i = 0; i < size; i++) {
        UINT32 v = (UINT8)(value >> (i * 8)), full;
        switch (wm) {
        case 0:
            v = (UINT8)((v >> rot) | (v << ((8u - rot) & 7u)));
            full = uvga_rop(rop, ((v * 0x01010101u) & g_uw.fnesr) | g_uw.fesr_sr, fbm, latch);
            break;
        case 1:
            full = latch;
            break;
        case 2:
            full = uvga_rop(rop, uvga_fill(v & 0x0Fu), fbm, latch);
            break;
        default:
            v = (UINT8)((v >> rot) | (v << ((8u - rot) & 7u)));
            full = uvga_rop(rop, g_uw.fsr, (v * 0x01010101u) & fbm, latch);
            break;
        }
        const UINT32 off = offset + i;
        UINT8 *p = &vs.memory[vga_plane_addr(off, 0) & VGA_VRAM_MASK];
        UINT32 word;
        if (__builtin_expect(g_uvga_mode == 2, 0)) {         /* 자가 검사 — 옛 길 결과와 워드 대조 */
            UINT32 before; memcpy(&before, p, 4);
            word = (before & ~fmap) | (full & fmap);
            vga_mem_write_byte(w + i, (UINT8)(value >> (i * 8)));
            UINT32 ref; memcpy(&ref, p, 4);
            g_uvga_checked++;
            if (ref != word && g_uvga_mism++ < 16)
                serial_printf("[vga-uvga] ★불일치 off=%x val=%02x wm=%d rop=%d rot=%d bm=%02x esr=%x sr=%x mask=%x latch=%08x "
                              "before=%08x fast=%08x ref=%08x\n",
                              (UINT64)off, (UINT64)(UINT8)(value >> (i * 8)), (UINT64)wm, (UINT64)rop, (UINT64)rot,
                              (UINT64)vs.graphics_ctrl.bitmask, (UINT64)vs.graphics_ctrl.enable_set_reset,
                              (UINT64)vs.graphics_ctrl.set_reset, (UINT64)g_uw.wmask, (UINT64)latch,
                              (UINT64)before, (UINT64)word, (UINT64)ref);
            if ((g_uvga_checked & 0xFFFFFu) == 0)
                serial_printf("[vga-uvga] 자가 검사 %d 바이트 · 불일치 %d\n", (UINT64)g_uvga_checked, (UINT64)g_uvga_mism);
            continue;
        }
        memcpy(&word, p, 4);
        word = (word & ~fmap) | (full & fmap);
        memcpy(p, &word, 4);
        if ((fmap & 0x00FF0000u) && (off & 0xE000u) == vs.charmap_address)   /* 평면 2 = 글꼴 — `vga_mem_write_byte` 의 charmap 추적 */
            vs.vga_charmap[off & 0x1FFF] = (UINT8)(word >> 16);
    }
}

/* §mmio-bulk (mmio.h) — a string run into the legacy trapped window, one
 * lookup for the whole run.  Per byte exactly vga_mem_write's loop (recorder,
 * bank-window arm, the plane pipeline); only the per-element dispatch — helper
 * round trip, region search — is paid once.  Same motivation as the Cirrus
 * writer: a BIOS mode set's `rep stos` clear must finish inside a frame, as it
 * does on a PCI card, or the old VRAM shows through in the new mode. */
static BOOLEAN vga_mem_write_bulk(void *ctx, UINT32 w, const UINT8 *src, UINT32 len, UINT32 esz)
{
    (void)esz;
    if (!len) return FALSE;
    if (g_bankwin_on < 0) (void)bankwin_armed();
    if (g_vgatr_on) vgatr_vramw(0xA0000u + w, len);
    for (UINT32 i = 0; i < len; i++) {
        if (g_bankwin_on > 0) bankwin_rec(0xA0000u + w + i, src[i], 1);
        vga_mem_write_byte(w + i, src[i]);
    }
    return TRUE;
}

/* ================================================================== */
/* MMIO trap management                                                */
/* ================================================================== */

/* Handle returned by mmio_register(), -1 = not registered */
static int vga_mmio_handle = -1;

/* TRUE while the 0xA0000 aperture is trapped (planar or Cirrus-scaled MMIO).  Lets
 * cirrus_update_bank skip the exit-sync vga_mem_ept_update() on every bank switch
 * when nothing is trapped — the normal ×1 packed fast path (Duke3D/UniVBE VRAM
 * sweeps hundreds of banks/frame) then pays zero extra cost. */
int vga_aperture_trapped(void) { return vga_mmio_handle >= 0; }
/* §mem-stat — A0000 창의 «상태» 한 줄 (JIT 의 [mem] 줄이 장치/ROM 버킷에 A0000 이 뜨면 붙인다).  왜 트랩인가를
 *   바로 읽게: trap 등록 여부 · 읽기 perm · chain4 · GR06 map · VBE(enabled/bpp/lfb) · Cirrus packed. */
const char *vga_a0000_state_str(void)
{
    static char b[96];
    UINT8 rp = 0;
    extern UINT8 *guest_pages_perm; extern UINTN g_guest_num_pages;
    if (guest_pages_perm && (0xA0000u >> 12) < g_guest_num_pages) rp = guest_pages_perm[0xA0000u >> 12];
    extern int cirrus_a0000_claim(void);
    int cc = vs.cirrus.active ? cirrus_a0000_claim() : -1;
    snprintf(b, sizeof b, "a0000: trap=%d%s perm=%c%c chain4=%d gr06.map=%u alpha=%d vbe=%d/%ubpp/lfb%d cirpk=%d",
             vga_mmio_handle >= 0, cc < 0 ? "" : cc == 2 ? "+cir(hole)" : cc == 1 ? "+cir(engine)" : "+cir(none)",
             (rp & 1u) ? 'R' : '-', (rp & 2u) ? 'W' : '-',
             vs.sequencer.chain_four ? 1 : 0, (unsigned)vs.graphics_ctrl.memory_mapping,
             vs.graphics_ctrl.graphics_alpha ? 1 : 0, vs.vbe.enabled ? 1 : 0, (unsigned)vs.vbe.bpp, vs.vbe.lfb_enabled ? 1 : 0,
             (vs.cirrus.active && (vs.cirrus.sr[0x07] & 0x01)) ? 1 : 0);
    return b;
}

/* The legacy registration's slot, so a diagnostic can say whether it is the one
 * mmio_region_index() picks for 0xA0000.  It can lose that race to the Cirrus
 * engine or win it, and which way it went is not derivable from any register. */
int vga_mem_mmio_slot(void) { return mmio_handle_slot(vga_mmio_handle); }

/*
 * Called when VGA mode-affecting registers change.
 *
 * Enables or disables the VRAM write trap for the legacy VGA window.
 * Both the EPT permissions and the MMIO dispatch callback are managed
 * together — the trap is only active when the current VGA mode
 * requires the write mode pipeline (latches, raster ops, bitmask).
 *
 * Trap ON:  planar / Mode X graphics modes
 * Trap OFF: text mode, chain-4 (Mode 13h), CGA direct, VBE
 */
/* Drop the VGA aperture registration WITHOUT restoring EPT perms — used when
 * the S3 old-MMIO window takes 0xA0000 over for the 2D register file and will
 * install its own trap and perms immediately after (vbe.c s3_update_mapping).
 * Restoring RW here would briefly hand the guest direct VRAM access to a
 * window that is about to be a register file. */
void vga_mem_ept_release(void)
{
    if (vga_mmio_handle < 0) return;
    mmio_unregister(vga_mmio_handle);
    vga_mmio_handle = -1;
}

void vga_mem_ept_update(void)
{
    g_tvga_live = FALSE;             /* §tvga — 같은 규칙 (끝에서만 다시 선다) */
    g_uvga_live = FALSE;             /* §uvga — 굳힌 창은 아래 끝에서만 다시 선다 (일찍 빠지는 갈래가 있다) */
    if (!vs.memory) return;
    vga_s3_bus_split_update();       /* §s3-planar-real — S3 평면 / 체인-4 버스 값 (같으면 바로 돌아간다) */

    /* While the S3 2D register file is mapped at 0xA0000 the VGA planar /
     * chain-4 trap logic must not touch the window — it belongs to the engine,
     * not to the framebuffer (86Box disables svga->mapping for exactly this). */
    if (s3_mmio_owns_a0000()) return;

    /* SMRAM overlay owns 0xA0000-0xBFFFF when active (BIOS open or
     * in-SMM).  Touching EPT here would clobber the overlay's RW
     * mapping and hang the SMI handler.  Skip until the overlay
     * deactivates; smm.c re-invokes us from deactivate_overlay() so
     * any pending trap state catches up at that point. */
    if (smm_overlay_active()) return;

    /* Cirrus 86Box-model rewrite: the Cirrus card owns the A0000 datapath via
     * its own full-trap engine (cirrus_mem_mapping_update) — there is no
     * EPT-direct fast-path and the legacy cirrus_packed / cir_scaled branches
     * below do not apply.  vga_card_try_mem_ept() runs it and returns TRUE so
     * we skip the legacy body.  S3 / no-card returns FALSE and falls through. */
    if (vga_card_try_mem_ept()) return;

    /*
     * §trap-is-about-the-store — what decides whether the aperture needs
     * emulating is WHERE A CPU BYTE LANDS, and nothing else.
     *
     * The reference settles that in svga_write_common (vid_svga.c:1928-1941)
     * with three cases and no others: chain-4 (byte picks the plane, address
     * keeps its low bits), chain2_write (odd/even), and everything else —
     * `addr <<= 2`, the plane-distributed store.  GR06 bit 0 appears in that
     * function exactly once, to set `fullchange`; it does not move a single
     * byte.  So an aperture is direct-linear only when the card says so
     * (chain-4, or the Cirrus packed window below), and must be emulated in
     * every other state.
     *
     * We used to require "graphics mode (GR06 bit 0) or a font load
     * (map_mask=0x04) or chain-2" on top of !chain-4, on the reasoning that
     * alphanumeric writes to A0000 are not worth a VMEXIT.  MEASURED cost of
     * that carve-out, vgafuzz-trio64 case 00E: the case programs planar 640
     * and then clears GR06 bit 0 while the attribute controller stays in
     * graphics.  We untrapped the window, the guest's 32 KB fill went straight
     * through EPT into whatever the pages last pointed at (VRAM 0x300000 — a
     * stale bank remap), and the renderer drew an empty screen while the guest
     * READ ITS OWN FILL BACK correctly through the same window.  The oracle
     * draws three bands of it.  A trap decision that a mode-set bit can turn
     * off is a decision about which emulation runs, and that is exactly what
     * must not depend on a bit the datapath ignores.
     *
     * What is left of the carve-out: nothing real.  This MMIO covers
     * 0xA0000-0xAFFFF only, and a text mode puts its page at 0xB8000 with
     * GR06 map 3 — which is the a0000_dark clause below, already trapped.  The
     * states that newly trap are the ones a fuzz builds: alphanumeric with the
     * window still at A0000.
     */
    /* Cirrus extended/packed mode (SR07 bit0) turns the 0xA0000 window into
     * a direct linear/banked aperture over VRAM — NOT the planar pipeline.
     * cirrus_update_bank() owns its mapping (RWX direct at the GR09-selected
     * bank offset).  Trapping it here would route packed 256-color writes
     * through the plane-distribute path, scattering each byte across the four
     * VGA planes instead of landing them linearly at the bank offset.  So
     * force the trap off, mirroring the QEMU/Bochs "linear aperture" behaviour
     * (the same way the DISPI/VBE banked path is served EPT-direct). */
    BOOLEAN cirrus_packed = vs.cirrus.active && (vs.cirrus.sr[0x07] & 0x01);

    /* Cirrus scaled aperture latch-copy (chain-4 off / GR0B ADDR_BY8|16 in packed
     * mode): trap so the ×2^ashift block copy is emulated (cirrus_scaled_ashift).
     * This is the window-move-scatter fix — packed ×1 drawing stays EPT-direct. */
    BOOLEAN cir_scaled = cirrus_scaled_ashift() != 0;

    /* §window-decode, EPT half.  When GR06 puts the window at B0000/B8000 the
     * card does not answer at A0000 at all, and an EPT-direct page cannot say
     * that — it is RAM, so it answers.  Trap so vga_mem_read_byte /
     * vga_mem_write_byte get to refuse (0xFF / dropped).  The old third clause
     * did the OPPOSITE for map=3: it forced the trap OFF exactly when the window
     * had moved away, which is how text-mode A0000 stayed live VRAM.  Cost is a
     * VMEXIT on accesses the hardware would have discarded. */
    BOOLEAN a0000_dark = vs.graphics_ctrl.memory_mapping >= 2
                      || s3_banked_window_dark()
                      || !vga_dispmem_on();          /* PCI04 b1 · MISC b1: memory not decoded */

    /* §chain2, EPT half.  Odd/even addressing moves the byte to a different plane
     * and a different plane offset (vga_mem.c §chain2), and an EPT-direct page
     * cannot do either — it stores where the CPU pointed.  So whenever either half
     * is armed the aperture has to be emulated, or WHETHER WE HAPPENED TO TRAP
     * would decide what the guest reads back, which is the one thing trapping must
     * never decide (§one-representation).  In practice this costs nothing new:
     * text modes are the common chain-2 state and their A0000 window is already
     * dark (GR06 map 3), so the clause only bites the odd states a fuzz builds. */
    BOOLEAN chain2 = !vs.sequencer.odd_even || vs.graphics_ctrl.odd_even;

    /* §trap-is-about-the-store — chain-4 and the Cirrus packed window are the
     * only direct-linear stores; everything else is `addr <<= 2` and has to be
     * emulated.  chain2 is no longer a term here because it is subsumed (a
     * chain-2 state is not chain-4), but it stays a term in trap_read below. */
    BOOLEAN need_trap = cir_scaled
                     || a0000_dark
                     || (!cirrus_packed && !vs.sequencer.chain_four)
                     || VGA_CARD_IDX == 1;   /* §dual-head — card 1 never maps the legacy pages (vga_card_shim.h) */

    /* Read-perm rule: graphics-mode planar branch (graphics_alpha=1)
     * needs read trap on so vga_mem_read_byte's read_mode 0 /
     * read_map_select branch fires — without it, EPT-direct read
     * always pulls from vs.memory[offset] (plane 0 alias) regardless
     * of the selected plane, breaking guest reads of plane 1/2/3.
     * map_mask=0x04 (SeaBIOS font load) keeps read direct: writes
     * land via the plane pipeline, but reads in that window are
     * either not happening at all or only target plane 2 (font
     * area) — direct read is harmless and saves VMEXITs. */
    BOOLEAN trap_read = need_trap && (vs.graphics_ctrl.graphics_alpha || cir_scaled
                                      || a0000_dark || chain2);
    static BOOLEAN last_trap_read = FALSE;

    /* Recorder: an untrapped aperture is the recorder's blind spot — the guest
     * writes pixels straight to VRAM and vga_mem_write never runs, so a trace
     * would report "this app barely touched VRAM" (POP did exactly that).  Log
     * the mapping decision itself, so the coverage report can state that the
     * period was direct chain-4 / packed writing rather than silently omit it. */
    if (g_vgatr_on) {
        static int last_state = -1, last_flags = -1;
        int state = (need_trap ? 1 : 0) | (trap_read ? 2 : 0);
        int flags = (int)((vs.sequencer.chain_four   ? 1u : 0u) |
                          (cirrus_packed             ? 2u : 0u) |
                          (cir_scaled                ? 4u : 0u) |
                          (vs.graphics_ctrl.graphics_alpha ? 8u : 0u) |
                          ((UINT32)vs.graphics_ctrl.memory_mapping << 4));
        /* Dedup on the whole trap DECISION (keying on the trap bits alone
         * reported stale flags for later modes) but NOT on map_mask: the plane
         * mask changes per write in chain-4 drawing, and keying on it turned
         * every write into a MAP record — 75,624 of them in one Doom trace,
         * each one flushing the per-frame aggregates and un-folding the SR02
         * storm.  map_mask stays in the payload, out of the key. */
        if (state != last_state || flags != last_flags) {
            last_state = state; last_flags = flags;
            vgatr_map((UINT8)state,
                      (UINT16)((vs.sequencer.chain_four   ? 1u : 0u) |
                               (cirrus_packed             ? 2u : 0u) |
                               (cir_scaled                ? 4u : 0u) |
                               (vs.graphics_ctrl.graphics_alpha ? 8u : 0u) |
                               ((UINT16)vs.graphics_ctrl.memory_mapping << 4)),
                      (UINT32)vs.sequencer.map_mask);
        }
    }

    if (need_trap && vga_mmio_handle < 0) {
        /* Entering trapping mode: register MMIO + set EPT perms */
        vga_mmio_handle = mmio_register(0xA0000, 0x10000, 0x00000, &vs,
                                        vga_mem_read, vga_mem_write);
        mmio_set_write_bulk(vga_mmio_handle, vga_mem_write_bulk);
        for (UINT32 i = 0; i < 16; i++)
            vm_set_page_perm(vcpu, 0xA0000 + i * GUEST_PAGE_SIZE,
                             !trap_read, FALSE, FALSE);
        last_trap_read = trap_read;
    } else if (need_trap) {
        /* Already registered — RE-APPLY the perms unconditionally.
         *
         * This used to run only when the read policy flipped, on the reasoning
         * that nothing else could have changed them.  Something else does: the
         * banked-window remaps (vbe_remap_window_to_bank via the DISPI BANK
         * handler and s3_update_bank, cirrus_update_bank on the other card) hand
         * all sixteen pages back RWX-direct, and the MMIO handle stays registered
         * — so the aperture was silently UNTRAPPED while this function believed it
         * was trapped, and every access bypassed the datapath it had just decided
         * to emulate.  Both bank paths already carry comments warning about it
         * from their side; this is the other side.
         *
         * Cost is 16 EPT perm writes on a mode-affecting register change, which is
         * rare by construction (this function is only called from the handlers that
         * change layout state), against a class of defect that presents as "the
         * emulation is wrong" and is really "the emulation never ran". */
        for (UINT32 i = 0; i < 16; i++)
            vm_set_page_perm(vcpu, 0xA0000 + i * GUEST_PAGE_SIZE,
                             !trap_read, FALSE, FALSE);
        last_trap_read = trap_read;
    } else if (!need_trap && vga_mmio_handle >= 0) {
        /* Leaving trapping mode: unregister MMIO + restore EPT to RW */
        mmio_unregister(vga_mmio_handle);
        vga_mmio_handle = -1;
        for (UINT32 i = 0; i < 16; i++)
            vm_set_page_perm(vcpu, 0xA0000 + i * GUEST_PAGE_SIZE,
                             TRUE, TRUE, TRUE);
        last_trap_read = FALSE;
    }

    /* §uvga 설치 — 창이 언체인드 평면 A0000 이면 원소 쓰기 콜백을 DOSBox 모양 쓰기로, 창 입력을 굳힌다. */
    if (vga_mmio_handle >= 0) {
        if (g_uvga_mode < 0) {
            const char *e = getenv("VGA_FASTWRITE");
            g_uvga_mode = (e && *e) ? (int)strtol(e, (char **)0, 10) : 1;
            serial_printf("[vga] §uvga 언체인드 평면 쓰기 = %a\n",
                          g_uvga_mode == 0 ? "옛 길 (VGA_FASTWRITE=0)" : g_uvga_mode == 2 ? "자가 검사 (VGA_FASTWRITE=2)" : "DOSBox 모양");
        }
        if (g_bankwin_on < 0) (void)bankwin_armed();
        BOOLEAN uvga = g_uvga_mode != 0 && !vs.cirrus.active && !vs.sequencer.chain_four
                    && vs.sequencer.odd_even && vs.sequencer.extended_mem   /* SR4 b1 window limit */
                    && vs.graphics_ctrl.memory_mapping <= 1
                    && !s3_banked_window_dark() && !s3_enhanced_memory_mapping();
        if (uvga) {
            g_uvga_bank = s3_aperture_bank_offset();
            vga_wpipe_recalc();
        }
        g_uvga_live = uvga;
        mmio_set_write(vga_mmio_handle, uvga ? vga_mem_write_uvga : vga_mem_write);
    }

    /* §tvga 문 — 텍스트 창 (B0000 / B8000) 의 판정을 굳힌다 (위 §tvga 머리). */
    if (g_tvga_mode < 0) {
        const char *e = getenv("VGA_FASTTEXT");
        g_tvga_mode = (e && *e) ? (int)strtol(e, (char **)0, 10) : 1;
        serial_printf("[vga] §tvga 텍스트 짧은 길 = %a\n",
                      g_tvga_mode == 0 ? "옛 길 (VGA_FASTTEXT=0)" : g_tvga_mode == 2 ? "자가 검사 (VGA_FASTTEXT=2)" : "켬");
    }
    if (g_bankwin_on < 0) (void)bankwin_armed();
    {
        const UINT8 map = vs.graphics_ctrl.memory_mapping;
        BOOLEAN tv = g_tvga_mode != 0 && !vs.cirrus.active && !vs.sequencer.chain_four
                  && (map == 2 || map == 3)
                  && !s3_banked_window_dark() && vga_dispmem_on() && !s3_enhanced_memory_mapping();
        if (tv) {
            /* vga_window_decodes 의 범위 · SR4 한계와 같은 산수 (chain-4 는 문에서 껐다) */
            const UINT32 base = (map == 2) ? 0x10000u : 0x18000u;
            UINT32 lim = (map == 2) ? 0x8000u : 0x8000u;
            if (!vs.sequencer.extended_mem) { UINT32 l = vs.sequencer.odd_even ? 0x4000u : 0x8000u; if (l < lim) lim = l; }
            g_tvga_base = base; g_tvga_lo = base; g_tvga_hi = base + lim;
        }
        g_tvga_live = tv;
    }
}
