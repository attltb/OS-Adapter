/*
 * src/guest/vga/s3d_3d.c — ViRGE/DX S3d 3D engine: 3D lines and 3D triangles.
 *
 * ── Where it comes from ────────────────────────────────────────────────────
 * Ported from 86Box tools/86box/src/src/video/vid_s3_virge.c:
 *   · register decode        1670-1820 (s3_virge_mmio_write_l, B0D4-B57C) —
 *                            done here at execute time from the raw dwords
 *   · s3d_t / s3d_state_t    129-192, 3451-3496
 *   · Z test / Z write       2188-2256 (Z_READ, Z_WRITE, Z_CLIP)
 *   · dither table, RGB15 / RGB24 / RGB15_TO_24 / RGB24_TO_24   57-62, 3416-3442
 *   · texel readers          3508-3593 (tex_ARGB1555/4444/8888[_nowrap])
 *   · samplers               3595-4049 (tex_sample_normal/mipmap/persp[_375]
 *                            [_filter]) — folded into one sampler, same math
 *   · dest_pixel_*           4051-4117 (gouraud, unlit, lit decal/reflection/
 *                            modulate)
 *   · tri()                  4119-4348 (trapezoid walker + span loop)
 *   · s3_virge_triangle()    4350-4495 (setup, mipmap base table, dispatch)
 * 86Box has NO 3D line (CMD 1000 falls into `default: return`).  The 3D line
 * here walks scanlines with the 2D line span rule (86Box s3_virge_bitblt
 * CMD_SET_COMMAND_LINE 3300-3365, the same rule our vbe.c s3d_line_poly uses)
 * and feeds each pixel through the same 3D pixel pipeline as triangles.
 *
 * ── Spec followed ──────────────────────────────────────────────────────────
 * docs/ref/datasheets/S3-DB019-B-ViRGE-1996-08.txt (line numbers below):
 *   §15.4.5 3D drawing 6830-6973 · §15.4.6 Z 6975-7003 · §15.4.7 MUX 7005-7050
 *   §15.4.8 pixel colour pipeline 7053-7288 · §19.4 3D registers 12887-14416
 *   · §19.1 shared registers 11760-11765
 * as amended by docs/ref/datasheets/S3-ViRGE-DX-GX-1997-04-delta.txt §3.4
 * 1956-2008 and §4.1 2287-2321 (ViRGE/DX: MMB508_31 = DX 3D mode).
 * Register list / contradictions: docs/device/CONFORMANCE-VIRGE-DX.md part B
 * §9-§13 and part DX §1.6 (D53-D58).
 *
 * ── Decisions where the spec states behaviour (deviations from 86Box) ─────
 *  D1 Z compare 000 = «z compare never passes» (§19 13319) — nothing is drawn.
 *     §15.4.6 6979-6980/7002-7003 says 000 «disables» Z instead; per the §19
 *     register description we take «never passes» (86Box agrees).
 *     110 = «Zs ≤ Zzb» (§19 13325, table 6992) not the prose «less than»
 *     (6995-6996) (86Box agrees).
 *  D2 MUX buffering (ZB MODE 01 / 10, §15.4.7 7005-7050) is implemented;
 *     86Box treats both as «no Z».  Defined only for 16 bpp destinations
 *     (7022-7025): any other destination format falls back to 86Box's «no Z».
 *  D3 Texture formats 011 Alpha4/Blend4, 100/101 Blend4 low/high nibble, 110
 *     palettized and 111 YU/YV are implemented (§15.4.8.1-2, 13263-13267);
 *     86Box decodes all of them as ARGB1555.  YU/YV takes 2 bytes per texel
 *     («16 bits/pixel equivalent», 13267) — 86Box's tex_size[] gives it 1.
 *     Blend4 generation runs AFTER filtering, on the filtered factor (7227-7229).
 *  D4 M2TPP / M8TPP interpolate between mipmap levels D and D+1 (7166-7175);
 *     86Box samples level D only.  Filtering is always on (86Box: a config
 *     option, default on).  MMB500_14-12 = 101 is Fast Bilinear on ViRGE/DX in
 *     both modes (delta 1975-1980, 2287; V2TPP is gone, 418) → bilinear on
 *     the single level; 86Box treats 101 as point sampling.
 *  D5 Wrap disabled (TWE = 0): the border colour replaces EVERY texel beyond
 *     the texture (7254-7257) — U or V outside [0, 1.0) i.e. any of bits 31-27
 *     set.  86Box substitutes only when all of bits 31-27 of (U|V) are set
 *     (negative coordinates) and wraps the positive overflow.
 *  D6 Flat (non-mipmapped, filter modes 1xx) textures use the SOURCE STRIDE
 *     field B4E4_11-0 as the byte offset between texel rows (13020-13023);
 *     86Box always uses 2^s texels.  If the guest leaves the field 0 we use
 *     86Box's 2^s width (a zero stride is never a sensible flat texture — this
 *     fallback is our choice, not the spec's).
 *  D7 ABC = 11 uses the SOURCE alpha «the original pixel alpha before
 *     texturing» (7282-7283) in every lighting mode; 86Box's complex-
 *     reflection path ADDS source alpha to the texel alpha instead.
 *  D8 Hardware clipping: scanlines below CLIP_B are skipped and drawing
 *     resumes at the right destination row.  86Box steps its row pointer by
 *     one stride for the whole skipped block (dest_offset -= dest_str once),
 *     drawing the remaining lines at the wrong address.
 *  D9 ViRGE/DX mode vs ViRGE-compatible mode is selected by MMB508_31 (delta
 *     2002-2008), not by the chip: in compatible mode (power-on default) the
 *     DB019-B formats hold (perspective U/V = S(4+s).(27-s)), in DX mode U/V
 *     are S23.8/U23.8 (2314-2321).  86Box picks its «_375» (DX) perspective
 *     math whenever the chip is a DX, regardless of MMB508_31.  We use 86Box's
 *     plain math in compatible mode and its _375 math in DX mode.
 *     DX mode further: wrap disable is unsupported → always wrap; TEX_BDR_CLR
 *     is meaningless → unused (2004-2007).  CMD 0001/0010 (non-perspective
 *     texture) are «reserved» there too, but the vendor HAL uses them in DX
 *     mode, so they draw as in compatible mode (§dx-nonpersp, 86Box agrees).
 *  D10 MIPMAP LEVEL SIZE is clamped to 9 («largest allowable s value is 9»,
 *     13281-13282); 86Box indexes its 10-entry level table with up to 15.
 *  D11 All VRAM accesses (destination, Z, texture) are masked with vram_mask
 *     byte by byte; 86Box writes destination pixels unmasked.  Colour channels
 *     are clamped to 0-255 when packed, so an out-of-range channel cannot
 *     bleed into its neighbour (86Box's RGB24 packs unclamped values); the
 *     blend/fog alpha factors are clamped likewise.
 *  Colour naming: in this 86Box tree the 3D colour paths are named correctly
 *  (state.r = B550 bits 15-0 RED START, TdRdX = B540 bits 15-0, fog_r = bits
 *  23-16, RGB15 puts r in bits 14-10, RGB24 r in bits 23-16, texel readers put
 *  red in r).  The r/b-packing quirk exists only in its streams YUV code (4926
 *  ff.), not here; we checked every channel and kept the spec's field names.
 *
 * ── Spec-silent choices kept from 86Box (tagged «spec-silent: 86Box») ─────
 *  span rule and sub-pixel attribute pre-step, X/Y clip arithmetic, S8.7 → 8
 *  bit colour (>> 7, clamp), S16.15 → 16-bit Z (bits 30-15), U/V integer at
 *  bit (27 - level) with 8 filter bits below it, bilinear weights and the
 *  +1-texel neighbour (no half-texel offset), perspective divide
 *  (2^46 / W, >> 12+s or 8+s), mipmap level = s - int(D), mipmap layout
 *  (largest level first, levels packed back to back), ARGB4444/1555 → 8 bit
 *  expansion, lighting formulas (reflection = add + clamp, modulate = a·b >> 8),
 *  fog (c·a + fog·(255-a)) / 255 with the source alpha, alpha blend
 *  (c·a + d·(255-a)) / 255, 16 bpp ordered dither (on, as 86Box's default),
 *  15→24 expansion of the destination for blending, fog applied to Gouraud
 *  triangles too (§19 13308 says it is unavailable there, 6841-6842 says lines
 *  and triangles both fog — contradictory, so 86Box), 8 bpp destination: no
 *  colour written (86Box «Not implemented yet»), Z still updated.
 *
 * ── Spec-silent AND 86Box-silent: our own choices (tagged «our choice») ────
 *  · 3D line attribute stepping: Z and colour deltas are added once per pixel
 *    along the line (each pixel inside END0..END1), clipped or not.
 *  · Alpha4/Blend4: alpha = high nibble, blend factor = low nibble.  Blend4
 *    factor n → COLOR0 + (COLOR1 - COLOR0)·n/15 (n=0 → COLOR0); Blend4-only
 *    texels have alpha 255.  Nibbles expand ×17 (as ARGB4444 does).
 *  · Palettized texels: index → r = g = b = index, alpha 255; fog and alpha
 *    blending are skipped («it cannot be texture lit, fogged or alpha
 *    blended», 7209-7210); an 8 bpp destination receives the index.
 *  · YU/YV: byte pairs Y0 U / Y1 V (texel 2n carries U, 2n+1 carries V — the
 *    format's name and the LPB 4:2:2 order, cf. vbe_render.c s3_sec_pixel),
 *    BT.601 studio-swing conversion as vbe_render.c's YCbCr-16.
 *  · Inter-level weight for M2TPP/M8TPP: D bits 26-19 (the top 8 fraction
 *    bits), (c_D·(256-f) + c_D+1·f) >> 8.
 *  · MUX: a Z word is 0x8000 | (Zs >> 1) (15-bit Z = top 15 bits of Zs).
 *  · DX logD (MMB508_31-29 = 101/110/111, delta 1990-2000): «L0 - k·fastlog2 D»
 *    gives the mipmap level number (0 = largest).  The delta defines neither
 *    fastlog2's fixed point, D's DX-mode format nor L0's: we take D as S4.27
 *    (TDS's format is not in the changed list), fastlog2 = exponent + 8-bit
 *    linear mantissa, L0 = MMB504_31-22 as U4.6.  ★A GUESS — mode 100
 *    («without D change») and compatible mode use D directly (86Box).
 *
 * ── Not ported ──────────────────────────────────────────────────────────────
 *  86Box's FIFO / render thread / changedvram / pixel and triangle counters
 *  (we are synchronous; the caller owns dirty tracking and S3D_DONE status).
 *
 * 86Box vid_s3_virge.c: Copyright 2008-2018 Sarah Walker, 2016-2018 Miran Grca (GPL-2.0-or-later).
 */
#include "guest/vga/s3d_3d.h"

/* ── CMD_SET (B100 / B500) fields, DB019-B 13219-13375 ── */
#define C3_AE        (1u << 0)
#define C3_HC        (1u << 1)
#define C3_FE        (1u << 17)
#define C3_ABC_SRC   (1u << 18)
#define C3_ABC_EN    (1u << 19)
#define C3_ZUP       (1u << 23)
#define C3_TWE       (1u << 26)
#define C3_CMD(c)    (((c) >> 27) & 0xFu)
#define C3_CMD_LINE  8u
#define C3_CMD_NOP   15u

#define R(off)       (regs[((off) - 0xB000u) >> 2])

typedef struct { INT32 r, g, b, a; } rgba_t;

/* Interpolated attributes at one pixel (86Box s3d_state_t r..w). */
typedef struct { INT32 r, g, b, a, u, v, d, w; } attr_t;

/* Everything decoded from the registers for one primitive. */
typedef struct {
    UINT8  *vram;
    UINT32  mask;
    UINT32  cmd;
    INT32   bpp;                         /* DEST FORMAT: 0 = 8, 1 = 16, 2 = 24 */
    INT32   clip_l, clip_r, clip_t, clip_b;
    UINT32  dest_base, dest_str, z_base, z_str;
    INT32   fog_r, fog_g, fog_b;
    INT32   zb_mode;                     /* effective: 0 normal, 1/2 MUX, 3 none */
    /* pixel colour source */
    INT32   kind;                        /* 0 Gouraud · 1 unlit tex · 2 lit tex */
    INT32   tb;                          /* lit: 0 reflection 1 modulate 2 decal */
    /* texture */
    INT32   tex_fmt, max_d, filter;
    BOOLEAN wrap, persp, dx_mode, flat, bilinear, interlevel;
    INT32   logd_mode, l0;
    UINT32  tbu, tbv;
    UINT32  tex_bdr_clr;
    INT32   c0[3], c1[3];                /* Blend4 COLOR0 / COLOR1, r g b */
    UINT32  lvl_addr[10], lvl_row[10], texel_bytes;
    /* x deltas (triangle) */
    INT32   dRdX, dGdX, dBdX, dAdX, dUdX, dVdX, dDdX, dWdX, dZdX;
} ctx_t;

static const INT32 dither[4][4] = {     /* spec-silent: 86Box 57-62 */
    { 0, 4, 1, 5 },
    { 6, 2, 7, 3 },
    { 1, 5, 0, 4 },
    { 7, 3, 6, 2 }
};

/* ── VRAM access (little-endian, masked byte by byte — D11) ── */
static UINT32 rd8(const ctx_t *c, UINT32 a)  { return c->vram[a & c->mask]; }
static UINT32 rd16(const ctx_t *c, UINT32 a) { return rd8(c, a) | (rd8(c, a + 1) << 8); }
static UINT32 rd32(const ctx_t *c, UINT32 a) { return rd16(c, a) | (rd16(c, a + 2) << 16); }
static void wr8(const ctx_t *c, UINT32 a, UINT32 v)  { c->vram[a & c->mask] = (UINT8)v; }
static void wr16(const ctx_t *c, UINT32 a, UINT32 v) { wr8(c, a, v); wr8(c, a + 1, v >> 8); }

static INT32 clamp8(INT32 x) { return x < 0 ? 0 : x > 255 ? 255 : x; }

/* ════════════════════════════ texture ════════════════════════════ */

/* One texel → rgba (Blend4 formats: the raw factor in r/g/b, generation comes
 * after filtering — D3).  `u`,`v` are texture coordinates with the texel
 * integer at bit (27 - level): 2^27 = the whole texture at every level
 * (spec-silent: 86Box 3508-3593). */
static void tex_texel(const ctx_t *c, INT32 level, INT32 u, INT32 v, rgba_t *o)
{
    UINT32 raw, y = 0, cu = 0, cv = 0;
    BOOLEAN border = !c->wrap && ((((UINT32)u | (UINT32)v) & 0xF8000000u) != 0);  /* D5 */
    INT32 shift = 27 - level;

    if (border) {
        raw = c->tex_bdr_clr;                       /* «same format as the texture» 13096-13098 */
        y = raw & 0xFF; cu = cv = (raw >> 8) & 0xFF; /* YU/YV border: our choice */
    } else {
        UINT32 tu = ((UINT32)u & 0x7FC0000u) >> shift;   /* spec-silent: 86Box (wrap = 2^level) */
        UINT32 tv = ((UINT32)v & 0x7FC0000u) >> shift;
        UINT32 row = c->lvl_addr[level] + tv * c->lvl_row[level];
        UINT32 a = row + tu * c->texel_bytes;
        switch (c->texel_bytes) {
        case 4:  raw = rd32(c, a); break;
        case 2:  raw = rd16(c, a); break;
        default: raw = rd8(c, a);  break;
        }
        if (c->tex_fmt == 7) {                      /* YU/YV pair: our choice (header) */
            UINT32 pair = row + (tu & ~1u) * 2u;
            y  = raw & 0xFF;
            cu = rd8(c, pair + 1);
            cv = rd8(c, pair + 3);
        }
    }

    switch (c->tex_fmt) {
    case 0:                                         /* ARGB8888 — 86Box 3566-3577 */
        o->r = (raw >> 16) & 0xFF; o->g = (raw >> 8) & 0xFF; o->b = raw & 0xFF;
        o->a = (raw >> 24) & 0xFF;
        break;
    case 1:                                         /* ARGB4444 — spec-silent: 86Box 3537-3548 */
        o->r = ((raw & 0x0F00) >> 4) | ((raw & 0x0F00) >> 8);
        o->g = (raw & 0x00F0) | ((raw & 0x00F0) >> 4);
        o->b = ((raw & 0x000F) << 4) | (raw & 0x000F);
        o->a = ((raw & 0xF000) >> 8) | ((raw & 0xF000) >> 12);
        break;
    case 2:                                         /* ARGB1555 — spec-silent: 86Box 3508-3519 */
        o->r = ((raw & 0x7C00) >> 7) | ((raw & 0x7000) >> 12);
        o->g = ((raw & 0x03E0) >> 2) | ((raw & 0x0380) >> 7);
        o->b = ((raw & 0x001F) << 3) | ((raw & 0x001C) >> 2);
        o->a = (raw & 0x8000) ? 0xFF : 0;
        break;
    case 3:                                         /* Alpha4/Blend4 — our choice: hi = alpha */
        o->r = o->g = o->b = (INT32)(raw & 0x0F) * 17;
        o->a = (INT32)((raw >> 4) & 0x0F) * 17;
        break;
    case 4:                                         /* Blend4, low nibble */
        o->r = o->g = o->b = (INT32)(raw & 0x0F) * 17;
        o->a = 0xFF;
        break;
    case 5:                                         /* Blend4, high nibble */
        o->r = o->g = o->b = (INT32)((raw >> 4) & 0x0F) * 17;
        o->a = 0xFF;
        break;
    case 6:                                         /* palettized — our choice: index in r/g/b */
        o->r = o->g = o->b = (INT32)(raw & 0xFF);
        o->a = 0xFF;
        break;
    default: {                                      /* YU/YV — BT.601 studio, our choice */
        INT32 cy = 298 * ((INT32)y - 16), d = (INT32)cu - 128, e = (INT32)cv - 128;
        o->r = clamp8((cy + 409 * e + 128) >> 8);
        o->g = clamp8((cy - 100 * d - 208 * e + 128) >> 8);
        o->b = clamp8((cy + 516 * d + 128) >> 8);
        o->a = 0xFF;
        break;
    }
    }
}

/* One level, point or bilinear (spec-silent: 86Box 3595-3653 — 8 filter bits,
 * neighbours at +1 texel, no half-texel offset). */
static void tex_level(const ctx_t *c, INT32 level, INT32 u, INT32 v, rgba_t *o)
{
    if (!c->bilinear) { tex_texel(c, level, u, v, o); return; }

    INT32 shift = 27 - level, off = 1 << shift;
    INT32 du = (u >> (shift - 8)) & 0xFF;
    INT32 dv = (v >> (shift - 8)) & 0xFF;
    rgba_t s[4];
    tex_texel(c, level, u,       v,       &s[0]);
    tex_texel(c, level, u + off, v,       &s[1]);
    tex_texel(c, level, u,       v + off, &s[2]);
    tex_texel(c, level, u + off, v + off, &s[3]);
    INT32 d0 = (256 - du) * (256 - dv), d1 = du * (256 - dv);
    INT32 d2 = (256 - du) * dv,         d3 = du * dv;
    o->r = (s[0].r * d0 + s[1].r * d1 + s[2].r * d2 + s[3].r * d3) >> 16;
    o->g = (s[0].g * d0 + s[1].g * d1 + s[2].g * d2 + s[3].g * d3) >> 16;
    o->b = (s[0].b * d0 + s[1].b * d1 + s[2].b * d2 + s[3].b * d3) >> 16;
    o->a = (s[0].a * d0 + s[1].a * d1 + s[2].a * d2 + s[3].a * d3) >> 16;
}

/* fastlog2 of an S4.27 D in 8.8 fixed point — DX logD, our GUESS (header). */
static INT32 fastlog2_d(UINT32 d)
{
    INT32 e = 31;
    while (e > 0 && !(d & (1u << e))) e--;
    UINT32 mant = (e >= 8) ? (d >> (e - 8)) & 0xFF : (d << (8 - e)) & 0xFF;
    return (e - 27) * 256 + (INT32)mant;
}

/* Mipmap level for the pixel (0 = smallest 1x1 texel .. max_d = largest, as
 * 86Box numbers its table) and the 8-bit weight towards the next smaller one. */
static INT32 tex_lod(const ctx_t *c, INT32 d, INT32 *frac)
{
    INT32 level;
    *frac = 0;
    if (c->dx_mode && c->logd_mode >= 5) {          /* L0 - k·fastlog2 D — GUESS */
        INT32 lod;
        if (d <= 0) return c->max_d;                /* log of ≤ 0: largest level (cf. 86Box d < 0) */
        INT32 fl = fastlog2_d((UINT32)d);
        INT32 k  = c->logd_mode == 5 ? fl : c->logd_mode == 6 ? 2 * fl : fl + fl / 2;
        lod = (c->l0 << 2) - k;                     /* L0 U4.6 → 8.8 */
        if (lod < 0) lod = 0;
        level = c->max_d - (lod >> 8);
        *frac = lod & 0xFF;
    } else {                                        /* spec-silent: 86Box 3660-3662 */
        if (d < 0) return c->max_d;
        level = c->max_d - ((d >> 27) & 0xF);
        *frac = (d >> 19) & 0xFF;                   /* our choice: top 8 fraction bits */
    }
    if (level <= 0) { *frac = 0; return 0; }
    return level;
}

/* Filter + generate: the texture colour for this pixel (§15.4.8.1-2). */
static void tex_sample(const ctx_t *c, const attr_t *s, rgba_t *o)
{
    INT32 u, v;
    if (c->persp) {                                 /* spec-silent: 86Box 3719-3731 / 3792-3807 */
        INT32 w = 0;
        if (s->w)
            w = (INT32)((((UINT64)1 << 27) << 19) / (UINT64)(INT64)s->w);
        INT32 sh = (c->dx_mode ? 8 : 12) + c->max_d;           /* D9 */
        u = (INT32)(((INT64)s->u * (INT64)w) >> sh) + (INT32)c->tbu;
        v = (INT32)(((INT64)s->v * (INT64)w) >> sh) + (INT32)c->tbv;
    } else {
        u = s->u + (INT32)c->tbu;
        v = s->v + (INT32)c->tbv;
    }

    INT32 frac = 0, level = c->flat ? c->max_d : tex_lod(c, s->d, &frac);
    tex_level(c, level, u, v, o);
    if (c->interlevel && frac && level > 0) {       /* M2TPP / M8TPP — D4 */
        rgba_t n;
        tex_level(c, level - 1, u, v, &n);
        o->r = (o->r * (256 - frac) + n.r * frac) >> 8;
        o->g = (o->g * (256 - frac) + n.g * frac) >> 8;
        o->b = (o->b * (256 - frac) + n.b * frac) >> 8;
        o->a = (o->a * (256 - frac) + n.a * frac) >> 8;
    }

    if (c->tex_fmt >= 3 && c->tex_fmt <= 5) {       /* Blend4 generation — our choice n/15 */
        INT32 f = o->r;                             /* 0..255 = n·17 */
        o->r = c->c0[0] + ((c->c1[0] - c->c0[0]) * f) / 255;
        o->g = c->c0[1] + ((c->c1[1] - c->c0[1]) * f) / 255;
        o->b = c->c0[2] + ((c->c1[2] - c->c0[2]) * f) / 255;
    }
}

/* ═══════════════════════ pixel pipeline ═══════════════════════ */

/* Z compare, §19 13318-13326 (D1). */
static BOOLEAN z_pass(UINT32 code, UINT32 zs, UINT32 zzb)
{
    switch (code) {
    case 0:  return FALSE;
    case 1:  return zs >  zzb;
    case 2:  return zs == zzb;
    case 3:  return zs >= zzb;
    case 4:  return zs <  zzb;
    case 5:  return zs != zzb;
    case 6:  return zs <= zzb;
    default: return TRUE;
    }
}

/* Source colour (86Box dest_pixel_* 4051-4117). */
static void pixel_colour(const ctx_t *c, const attr_t *s, rgba_t *o)
{
    if (c->kind == 0) {                             /* Gouraud / 3D line — spec-silent: 86Box */
        o->r = clamp8(s->r >> 7);
        o->g = clamp8(s->g >> 7);
        o->b = clamp8(s->b >> 7);
        o->a = clamp8(s->a >> 7);
        return;
    }
    tex_sample(c, s, o);
    if (c->kind == 2 && c->tb == 0) {               /* complex reflection: add, max 1 (7245-7246) */
        o->r = clamp8(o->r + (s->r >> 7));
        o->g = clamp8(o->g + (s->g >> 7));
        o->b = clamp8(o->b + (s->b >> 7));
    } else if (c->kind == 2 && c->tb == 1) {        /* modulate — spec-silent: 86Box a·b >> 8 */
        o->r = (o->r * clamp8(s->r >> 7)) >> 8;
        o->g = (o->g * clamp8(s->g >> 7)) >> 8;
        o->b = (o->b * clamp8(s->b >> 7)) >> 8;
    }                                               /* unlit / decal: the texel as is */
    if (c->cmd & C3_ABC_SRC)                        /* ABC = x1: source alpha (D7) */
        o->a = clamp8(s->a >> 7);
    else
        o->a = clamp8(o->a);
}

/* One pixel through Z → colour → fog → alpha blend → write (§15.4.8, Figure
 * 15-7; Z first, 7001-7003).  `zs` is the 16-bit source Z. */
static void plot(const ctx_t *c, INT32 x, INT32 y, UINT32 dest_addr, UINT32 z_addr,
                 UINT32 zs, const attr_t *s)
{
    UINT32 zcode = (c->cmd >> 20) & 7;
    BOOLEAN pal = c->kind != 0 && c->tex_fmt == 6;
    rgba_t o;

    if (c->zb_mode == 1) {                          /* MUX Z pass (7034-7042): no colour */
        UINT32 wd = rd16(c, dest_addr), z15 = zs >> 1;
        if (!(wd & 0x8000u) || ((c->cmd & C3_ZUP) && z_pass(zcode, z15, wd & 0x7FFFu)))
            wr16(c, dest_addr, 0x8000u | z15);
        return;
    }
    if (c->zb_mode == 2) {                          /* MUX draw pass (7044-7050) */
        UINT32 wd = rd16(c, dest_addr);
        if (!(wd & 0x8000u) || (wd & 0x7FFFu) != (zs >> 1)) return;
    }
    if (c->zb_mode == 0) {                          /* spec-silent: 86Box Z_READ / Z_CLIP */
        if (!z_pass(zcode, zs, rd16(c, z_addr))) return;
    }

    pixel_colour(c, s, &o);

    if ((c->cmd & C3_FE) && !pal) {                 /* fog — spec-silent: 86Box 4253-4258 */
        INT32 a = clamp8(s->a >> 7);
        o.r = (o.r * a + c->fog_r * (255 - a)) / 255;
        o.g = (o.g * a + c->fog_g * (255 - a)) / 255;
        o.b = (o.b * a + c->fog_b * (255 - a)) / 255;
    }

    if ((c->cmd & C3_ABC_EN) && !pal && c->zb_mode != 2) {   /* alpha — spec-silent: 86Box 4260-4284 */
        INT32 dr = 0, dg = 0, db = 0, a = o.a;
        if (c->bpp == 1) {
            UINT32 v = rd16(c, dest_addr);
            db = (INT32)(((v & 0x001F) << 3) | ((v & 0x001F) >> 2));
            dg = (INT32)(((v & 0x03E0) >> 2) | ((v & 0x03E0) >> 7));
            dr = (INT32)(((v & 0x7C00) >> 7) | ((v & 0x7C00) >> 12));
        } else if (c->bpp == 2) {
            db = (INT32)rd8(c, dest_addr);
            dg = (INT32)rd8(c, dest_addr + 1);
            dr = (INT32)rd8(c, dest_addr + 2);
        }                                           /* 8 bpp: 86Box «not implemented» → dest 0 */
        o.r = (o.r * a + dr * (255 - a)) / 255;
        o.g = (o.g * a + dg * (255 - a)) / 255;
        o.b = (o.b * a + db * (255 - a)) / 255;
    }

    INT32 r = clamp8(o.r), g = clamp8(o.g), b = clamp8(o.b);
    switch (c->bpp) {
    case 0:                                         /* 8 bpp: only a palettized decal is defined */
        if (pal) wr8(c, dest_addr, (UINT32)r);
        break;
    case 1: {                                       /* ZRGB1555, dithered — spec-silent: 86Box RGB15 */
        INT32 add = dither[y & 3][x & 3];
        INT32 dr = r > 248 ? 248 : r + add;
        INT32 dg = g > 248 ? 248 : g + add;
        INT32 db = b > 248 ? 248 : b + add;
        wr16(c, dest_addr, (UINT32)(((db >> 3) & 0x1F) | (((dg >> 3) & 0x1F) << 5) |
                                    (((dr >> 3) & 0x1F) << 10)));
        break;
    }
    case 2:                                         /* RGB888, B G R in memory */
        wr8(c, dest_addr, (UINT32)b);
        wr8(c, dest_addr + 1, (UINT32)g);
        wr8(c, dest_addr + 2, (UINT32)r);
        break;
    default:                                        /* reserved formats: 86Box writes nothing */
        break;
    }

    if (c->zb_mode == 0 && (c->cmd & C3_ZUP))       /* ZUP (13336-13338) */
        wr16(c, z_addr, zs);
}

/* ═══════════════════════ common decode ═══════════════════════ */

/* `col` = 0x000 (line column B0xx) or 0x400 (triangle column B4xx). */
static void decode_common(ctx_t *c, const UINT32 *regs, UINT32 col, UINT32 cmd,
                          UINT8 *vram, UINT32 vram_mask)
{
    c->vram = vram;
    c->mask = vram_mask;
    c->cmd  = cmd;
    c->bpp  = (INT32)((cmd >> 2) & 7);
    c->z_base    = R(0xB0D4 + col) & 0x3FFFF8u;     /* bits 21-3 (12891-12911) */
    c->dest_base = R(0xB0D8 + col) & 0x3FFFF8u;
    c->clip_l = (INT32)((R(0xB0DC + col) >> 16) & 0x7FF);   /* §19: 26-16 L, 10-0 R */
    c->clip_r = (INT32)(R(0xB0DC + col) & 0x7FF);
    c->clip_t = (INT32)((R(0xB0E0 + col) >> 16) & 0x7FF);
    c->clip_b = (INT32)(R(0xB0E0 + col) & 0x7FF);
    c->dest_str = (R(0xB0E4 + col) >> 16) & 0xFF8u;
    c->z_str    = R(0xB0E8 + col) & 0xFF8u;
    c->fog_b = (INT32)(R(0xB0F4 + col) & 0xFF);
    c->fog_g = (INT32)((R(0xB0F4 + col) >> 8) & 0xFF);
    c->fog_r = (INT32)((R(0xB0F4 + col) >> 16) & 0xFF);
    c->zb_mode = (INT32)((cmd >> 24) & 3);
    if ((c->zb_mode == 1 || c->zb_mode == 2) && c->bpp != 1)
        c->zb_mode = 3;                             /* MUX needs 16 bpp (D2) */
    c->kind = 0;
    c->tex_fmt = 0;
}

/* ═══════════════════════ 3D triangle ═══════════════════════ */

typedef struct {
    attr_t  base;                                   /* edge-02 values for the scanline */
    UINT32  base_z;
    INT32   x1, x2, y;
    INT32   dRdY, dGdY, dBdY, dAdY, dUdY, dVdY, dDdY, dWdY, dZdY;
    BOOLEAN ltr;
} tri_t;

static void step_x(const ctx_t *c, attr_t *s, UINT32 *z, INT32 n)
{
    *z   += (UINT32)(c->dZdX * n);
    s->u += c->dUdX * n; s->v += c->dVdX * n;
    s->r += c->dRdX * n; s->g += c->dGdX * n; s->b += c->dBdX * n; s->a += c->dAdX * n;
    s->d += c->dDdX * n; s->w += c->dWdX * n;
}

static void step_y(tri_t *t, INT32 n, INT32 dx1, INT32 dx2)
{
    t->base.u += t->dUdY * n; t->base.v += t->dVdY * n;
    t->base_z += (UINT32)(t->dZdY * n);
    t->base.r += t->dRdY * n; t->base.g += t->dGdY * n; t->base.b += t->dBdY * n;
    t->base.a += t->dAdY * n; t->base.d += t->dDdY * n; t->base.w += t->dWdY * n;
    t->x1 += dx1 * n;
    t->x2 += dx2 * n;
}

/* One trapezoid: 86Box tri() 4119-4348.  Span rule, sub-pixel pre-step and
 * clip arithmetic are spec-silent: 86Box; row addressing fixed (D8). */
static void trapezoid(const ctx_t *c, tri_t *t, INT32 yc, INT32 dx1, INT32 dx2)
{
    INT32 x_dir = t->ltr ? 1 : -1;
    INT32 y_count = yc;
    UINT32 bpp_bytes = (UINT32)c->bpp + 1;

    if (c->cmd & C3_HC) {
        if (t->y < c->clip_t)
            return;
        if (t->y > c->clip_b) {
            INT32 diff_y = t->y - c->clip_b;
            if (diff_y > y_count)
                diff_y = y_count;
            step_y(t, diff_y, dx1, dx2);
            t->y -= diff_y;
            y_count -= diff_y;
        }
        if ((t->y - y_count) < c->clip_t)
            y_count = (t->y - c->clip_t) + 1;
    }

    for (; y_count > 0; y_count--) {
        INT32 x  = (t->x1 + ((1 << 20) - 1)) >> 20;
        INT32 xe = (t->x2 + ((1 << 20) - 1)) >> 20;
        UINT32 z = t->base_z ? (t->base_z << 1) : 0;    /* S16.15 → Z in bits 31-16 */
        UINT32 dest_off = c->dest_base + (UINT32)t->y * c->dest_str;
        UINT32 z_off    = c->z_base + (UINT32)t->y * c->z_str;

        if (x_dir < 0) {
            x--;
            xe--;
        }

        if (x != xe && ((x_dir > 0 && x < xe) || (x_dir < 0 && x > xe))) {
            INT32 dx = (x_dir > 0) ? ((31 - ((t->x1 - 1) >> 15)) & 0x1F)
                                   : (((t->x1 - 1) >> 15) & 0x1F);
            attr_t s;
            if (x_dir > 0)
                dx += 1;

            s.r = t->base.r + ((c->dRdX * dx) >> 5);
            s.g = t->base.g + ((c->dGdX * dx) >> 5);
            s.b = t->base.b + ((c->dBdX * dx) >> 5);
            s.a = t->base.a + ((c->dAdX * dx) >> 5);
            s.u = t->base.u + ((c->dUdX * dx) >> 5);
            s.v = t->base.v + ((c->dVdX * dx) >> 5);
            s.w = t->base.w + ((c->dWdX * dx) >> 5);
            s.d = t->base.d + ((c->dDdX * dx) >> 5);
            z  += (UINT32)((c->dZdX * dx) >> 5);

            if (c->cmd & C3_HC) {
                if (x_dir > 0) {
                    if (x > c->clip_r || xe < c->clip_l)
                        goto skip_line;
                    if (xe > c->clip_r)
                        xe = c->clip_r + 1;
                    if (x < c->clip_l) {
                        step_x(c, &s, &z, c->clip_l - x);
                        x = c->clip_l;
                    }
                } else {
                    if (x < c->clip_l || xe > c->clip_r)
                        goto skip_line;
                    if (xe < c->clip_l)
                        xe = c->clip_l - 1;
                    if (x > c->clip_r) {
                        step_x(c, &s, &z, x - c->clip_r);
                        x = c->clip_r;
                    }
                }
            }

            {
                UINT32 dest_addr = dest_off + (UINT32)x * bpp_bytes;
                UINT32 z_addr    = z_off + ((UINT32)x << 1);
                x  &= 0xFFF;
                xe &= 0xFFF;
                for (; x != xe; x = (x + x_dir) & 0xFFF) {
                    plot(c, x, t->y, dest_addr, z_addr, z >> 16, &s);
                    step_x(c, &s, &z, 1);
                    dest_addr += (UINT32)(x_dir * (INT32)bpp_bytes);
                    z_addr    += (UINT32)(x_dir * 2);
                }
            }
        }
skip_line:
        step_y(t, 1, dx1, dx2);
        t->y--;
    }
}

void s3d_3d_execute(const UINT32 *regs, UINT8 *vram, UINT32 vram_mask)
{
    ctx_t c;
    tri_t t;
    UINT32 cmd = R(0xB500);
    UINT32 op  = C3_CMD(cmd);

    if (!regs || !vram)
        return;
    /* 0000 Gouraud · 0001 lit · 0010 unlit · 0101 lit+persp · 0110 unlit+persp;
     * 0011/0100/0111/1001-1110 reserved, 1000 is the line unit's, 1111 NOP. */
    if (op != 0 && op != 1 && op != 2 && op != 5 && op != 6)
        return;

    decode_common(&c, regs, 0x400, cmd, vram, vram_mask);

    c.dx_mode   = (R(0xB508) >> 31) != 0;                   /* delta 2002-2008 */
    c.logd_mode = (INT32)((R(0xB508) >> 29) & 7);
    c.l0        = (INT32)((R(0xB504) >> 22) & 0x3FF);       /* MMB504_31-22 */
    /* §dx-nonpersp: the DX delta (2004-2005) calls CMD 0001/0010 reserved
     * once MMB508_31 = 1, but the vendor Direct3D HAL draws with them in DX
     * mode (DH4PK sailing screen: lit texture CMD 0001 with B508 = 80003f00 —
     * the wind/ship and helm boxes).  86Box draws them with its plain
     * non-perspective sampler whatever the mode; we do the same.  The HAL
     * writes the SAME U/V words for these triangles in compatible and DX mode
     * (traced), so U/V keep the compatible-mode format here.  It does not
     * rewrite TBU/TBV for them: in DX mode B504/B508 b19-0 still hold the
     * previous perspective triangle's base (the sea's f300 / 3f00), which,
     * applied, tears both boxes apart.  Our choice: DX-mode non-perspective
     * triangles take no TBU/TBV (see the tbu/tbv lines below). */

    c.kind  = (op == 0) ? 0 : (op == 1 || op == 5) ? 2 : 1;
    c.tb    = (INT32)((cmd >> 15) & 3);
    if (c.kind == 2 && c.tb == 3)
        return;                                             /* TB 11 reserved (86Box: return) */
    c.persp = (op == 5 || op == 6);

    c.tex_fmt = (INT32)((cmd >> 5) & 7);
    c.max_d   = (INT32)((cmd >> 8) & 0xF);
    if (c.max_d > 9) c.max_d = 9;                           /* D10 */
    c.filter  = (INT32)((cmd >> 12) & 7);
    c.flat       = (c.filter & 4) != 0;                     /* 1xx: single level */
    c.bilinear   = c.filter == 2 || c.filter == 3 || c.filter >= 5;   /* D4; 111 → 86Box */
    c.interlevel = c.filter == 1 || c.filter == 3;
    c.wrap = c.dx_mode || (cmd & C3_TWE) != 0;
    c.tbv  = (R(0xB504) & 0xFFFFFu) << 11;                  /* spec-silent: 86Box 4357-4358 */
    c.tbu  = (R(0xB508) & 0xFFFFFu) << 11;
    if (c.dx_mode && !c.persp)
        c.tbu = c.tbv = 0;                                  /* §dx-nonpersp */
    c.tex_bdr_clr = R(0xB4F0) & 0xFFFFFFu;
    c.c0[0] = (INT32)((R(0xB4F8) >> 16) & 0xFF); c.c0[1] = (INT32)((R(0xB4F8) >> 8) & 0xFF);
    c.c0[2] = (INT32)(R(0xB4F8) & 0xFF);
    c.c1[0] = (INT32)((R(0xB4FC) >> 16) & 0xFF); c.c1[1] = (INT32)((R(0xB4FC) >> 8) & 0xFF);
    c.c1[2] = (INT32)(R(0xB4FC) & 0xFF);

    /* Mipmap table — spec-silent: 86Box 4377-4382 (largest level first). */
    {
        static const UINT8 bytes[8] = { 4, 2, 2, 1, 1, 1, 1, 2 };   /* D3: YU/YV = 2 */
        UINT32 base = R(0xB4EC) & 0x3FFFF8u;
        UINT32 src_str = R(0xB4E4) & 0xFF8u;
        c.texel_bytes = bytes[c.tex_fmt];
        for (INT32 l = 9; l >= 0; l--) {
            c.lvl_addr[l] = base;
            c.lvl_row[l]  = c.texel_bytes << l;
            if (l <= c.max_d)
                base += (1u << (l * 2)) * c.texel_bytes;
        }
        if (c.flat && src_str)                              /* D6 */
            c.lvl_row[c.max_d] = src_str;
    }

    c.dWdX = (INT32)R(0xB50C);
    c.dDdX = (INT32)R(0xB518);
    c.dVdX = (INT32)R(0xB51C);
    c.dUdX = (INT32)R(0xB520);
    c.dBdX = (INT16)(R(0xB53C) & 0xFFFF); c.dGdX = (INT16)(R(0xB53C) >> 16);
    c.dRdX = (INT16)(R(0xB540) & 0xFFFF); c.dAdX = (INT16)(R(0xB540) >> 16);
    c.dZdX = (INT32)R(0xB554);

    t.dWdY = (INT32)R(0xB510);
    t.dDdY = (INT32)R(0xB524);
    t.dVdY = (INT32)R(0xB528);
    t.dUdY = (INT32)R(0xB52C);
    t.dBdY = (INT16)(R(0xB544) & 0xFFFF); t.dGdY = (INT16)(R(0xB544) >> 16);
    t.dRdY = (INT16)(R(0xB548) & 0xFFFF); t.dAdY = (INT16)(R(0xB548) >> 16);
    t.dZdY = (INT32)R(0xB558);

    t.base.w = (INT32)R(0xB514);
    t.base.d = (INT32)R(0xB530);
    t.base.v = (INT32)R(0xB534);
    t.base.u = (INT32)R(0xB538);
    t.base.b = (INT32)(R(0xB54C) & 0xFFFF);  t.base.g = (INT32)(R(0xB54C) >> 16);
    t.base.r = (INT32)(R(0xB550) & 0xFFFF);  t.base.a = (INT32)(R(0xB550) >> 16);
    t.base_z = R(0xB55C);


    {
        INT32  dxdy12 = (INT32)R(0xB560), xend12 = (INT32)R(0xB564);
        INT32  dxdy01 = (INT32)R(0xB568), xend01 = (INT32)R(0xB56C);
        INT32  dxdy02 = (INT32)R(0xB570);
        UINT32 yc = R(0xB57C);
        t.x1  = (INT32)R(0xB574);
        t.y   = (INT32)(R(0xB578) & 0x7FF);                 /* TYS bits 10-0 */
        t.ltr = (yc >> 31) != 0;                            /* 1 = left to right (14411) */
        t.x2  = xend01;
        trapezoid(&c, &t, (INT32)((yc >> 16) & 0x7FF), dxdy02, dxdy01);
        t.x2  = xend12;
        trapezoid(&c, &t, (INT32)(yc & 0x7FF), dxdy02, dxdy12);
    }
}

/* ═══════════════════════ 3D line ═══════════════════════ */

/* §15.4.5.1 6846-6859 + §19 B144-B17C.  Scanline walk and END0/END1 trimming
 * are the 2D line's (spec-silent: 86Box s3_virge_bitblt LINE 3300-3365); every
 * pixel on the line goes through plot() with Gouraud colour, Z, fog and alpha
 * blending (FE / ABC apply to lines, 6841-6842; texture alpha = source alpha
 * since a line has no texture). */
void s3d_3d_execute_line(const UINT32 *regs, UINT8 *vram, UINT32 vram_mask)
{
    ctx_t c;
    attr_t s;
    UINT32 cmd = R(0xB100);

    if (!regs || !vram || C3_CMD(cmd) != C3_CMD_LINE)
        return;
    decode_common(&c, regs, 0x000, cmd, vram, vram_mask);

    INT32 dB = (INT16)(R(0xB144) & 0xFFFF), dG = (INT16)(R(0xB144) >> 16);
    INT32 dR = (INT16)(R(0xB148) & 0xFFFF), dA = (INT16)(R(0xB148) >> 16);
    INT32 dZ = (INT32)R(0xB158);
    s.b = (INT32)(R(0xB14C) & 0xFFFF); s.g = (INT32)(R(0xB14C) >> 16);
    s.r = (INT32)(R(0xB150) & 0xFFFF); s.a = (INT32)(R(0xB150) >> 16);
    s.u = s.v = s.d = s.w = 0;
    UINT32 zacc = R(0xB15C);

    INT32 xend0 = (INT32)((R(0xB16C) >> 16) & 0x7FF);
    INT32 xend1 = (INT32)(R(0xB16C) & 0x7FF);
    INT32 ldx   = (INT32)R(0xB170);
    INT32 xs    = (INT32)R(0xB174);
    INT32 y     = (INT32)(R(0xB178) & 0x7FF);
    INT32 cnt   = (INT32)(R(0xB17C) & 0x7FF);
    BOOLEAN ltr = (R(0xB17C) >> 31) != 0;                   /* DIR: 1 = left to right */
    UINT32 bpp_bytes = (UINT32)c.bpp + 1;

    for (INT32 h = cnt; h > 0; h--) {
        INT32 x = xs >> 20, new_x;
        BOOLEAN first = TRUE;
        if (h == cnt && ((ltr && x > xend0) || (!ltr && x < xend0))) x = xend0;
        new_x = (h == 1) ? xend1 + (ltr ? 1 : -1) : (xs + ldx) >> 20;
        if (!((ltr && x > new_x) || (!ltr && x < new_x))) {
            do {
                BOOLEAN on = TRUE;
                if ((h == cnt || !first) && ((ltr && x < xend0) || (!ltr && x > xend0))) on = FALSE;
                if ((h == 1 || !first) && ((ltr && x > xend1) || (!ltr && x < xend1)))   on = FALSE;
                if (on) {
                    BOOLEAN clipped = (cmd & C3_HC) &&
                        (x < c.clip_l || x > c.clip_r || y < c.clip_t || y > c.clip_b);
                    if (!clipped) {
                        UINT32 z = zacc ? (zacc << 1) : 0;  /* as the triangle: S16.15 → bits 31-16 */
                        plot(&c, x, y,
                             c.dest_base + (UINT32)y * c.dest_str + (UINT32)x * bpp_bytes,
                             c.z_base + (UINT32)y * c.z_str + ((UINT32)x << 1),
                             z >> 16, &s);
                    }
                    /* our choice: attributes advance once per pixel on the line */
                    s.r += dR; s.g += dG; s.b += dB; s.a += dA;
                    zacc += (UINT32)dZ;
                }
                if (x < new_x) x++; else if (x > new_x) x--;
                first = FALSE;
            } while (x != new_x);
        }
        xs += ldx;
        y--;
    }
}

/* ═══════════════════════ trigger rule ═══════════════════════ */

int s3d_3d_should_fire(UINT32 off, UINT32 val, UINT32 cmd_set)
{
    switch (off & ~3u) {
    case 0xB500: return (val & C3_AE) ? 0 : 1;              /* AE = 0: CMD_SET write executes */
    case 0xB100: return (val & C3_AE) ? 0 : 2;
    case 0xB57C: return (cmd_set & C3_AE) ? 1 : 0;          /* AE = 1: last register of the set */
    case 0xB17C: return (cmd_set & C3_AE) ? 2 : 0;
    default:     return 0;
    }
}
