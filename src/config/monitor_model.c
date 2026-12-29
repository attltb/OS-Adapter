/*
 * monitor_model.c — see monitor_model.h.
 *
 * The EDIDs are built from each model's numbers: VESA DMT timings for the CRTs and the 2002 LCD,
 * CVT reduced blanking for the 2007 wide LCD (as its period panels).  The EDID version is the
 * period's — 1.1 for 1996 (1.3 is 2000) — except the 1997 CRT, which is the old built-in monitor
 * (1.3) unchanged.  All are analog (a VGA cable; our cards have no DVI).  «OSA» is not a checked
 * PNP vendor ID; each model is its own product code, so Windows sees a new monitor when it changes.
 * tools/osa-edid.c writes one to a file (86run gives it to 86Box); edid-decode reads them.
 */
#include "config/monitor_model.h"

typedef struct {
    UINT16 pclk10k;                        /* pixel clock, 10 kHz */
    UINT16 ha, hb, hfp, hsw, va, vb, vfp, vsw;
    UINT8  flags;                          /* 0x18 −/− · 0x1E +/+ · 0x1A H+ V− */
} dtd_t;

typedef struct {
    monitor_model_info_t info;
    UINT16 product, year;
    UINT8  week, rev;                      /* EDID 1.<rev> */
    UINT8  hcm, vcm, features;
    UINT8  est[3];
    UINT8  std[16];                        /* 8 standard timings · 01 01 = unused */
    dtd_t  dtd;
    UINT16 hmm, vmm;
    UINT8  vmin, vmax, hmin, hmax, pclk10m; /* range limits: Hz · kHz · 10 MHz */
    char   mname[14];
    BOOLEAN dummy4;                        /* 4th descriptor = dummy (0x10) · else none-zero padding */
} model_t;

#define NOSTD 0x01, 0x01
static const model_t k_models[] = {
    { { "none", "14\" VGA (no DDC)", 0, 0, 0 }, 0 },
    /* 1996 · 15" — 800x600@60 preferred · up to 1280x1024@60 (64 kHz) */
    { { "crt15-1996", "15\" CRT 800x600", 1996, 800, 600 },
      0x0002, 1996, 20, 1, 28, 21, 0xEA,
      { 0xAF, 0xCE, 0x00 },
      { 0x31, 0x59,  0x45, 0x59,  0x81, 0x80,  NOSTD, NOSTD, NOSTD, NOSTD, NOSTD },
      { 4000, 800, 256, 40, 128, 600, 28, 1, 4, 0x1E }, 280, 210,
      50, 120, 30, 70, 11, "OSA 15 CRT", FALSE },
    /* 1997 · 17" — the old built-in monitor, unchanged (1024x768@60 · up to 1600x1200@75) */
    { { "crt17-1997", "17\" CRT 1024x768", 1997, 1024, 768 },
      0x0001, 1997, 48, 3, 32, 24, 0xEB,
      { 0xFF, 0xFF, 0x80 },
      { 0x31, 0x59,  0x45, 0x59,  0x61, 0x59,  0x71, 0x4F,  0x81, 0x80,  0x81, 0x99,  0xA9, 0x40,  0xA9, 0x4F },
      { 6500, 1024, 320, 24, 136, 768, 38, 3, 6, 0x18 }, 320, 240,
      45, 125, 30, 115, 30, "OS Adapter", TRUE },
    /* 2002 · 17" LCD on a VGA cable — 1280x1024@60 native */
    { { "lcd17-2002", "17\" LCD 1280x1024", 2002, 1280, 1024 },
      0x0003, 2002, 30, 3, 34, 27, 0xEA,
      { 0xAF, 0xCF, 0x00 },
      { 0x81, 0x80,  0x71, 0x4F,  NOSTD, NOSTD, NOSTD, NOSTD, NOSTD, NOSTD },
      { 10800, 1280, 408, 48, 112, 1024, 42, 1, 3, 0x1E }, 338, 270,
      56, 76, 30, 82, 14, "OSA 17 LCD", TRUE },
    /* 2002 · 19" CRT — 1280x1024@60 preferred · up to 1600x1200@85 */
    { { "crt19-2002", "19\" CRT 1280x1024", 2002, 1280, 1024 },
      0x0004, 2002, 30, 3, 36, 27, 0xEB,
      { 0xFF, 0xFF, 0x80 },
      { 0x31, 0x59,  0x45, 0x59,  0x61, 0x59,  0x71, 0x4F,  0x81, 0x99,  0xA9, 0x40,  0xA9, 0x4F,  0xA9, 0x59 },
      { 10800, 1280, 408, 48, 112, 1024, 42, 1, 3, 0x1E }, 360, 270,
      50, 160, 30, 110, 25, "OSA 19 CRT", TRUE },
    /* 2007 · 20" wide LCD on a VGA cable — 1680x1050@60 (CVT-RB) native */
    { { "lcd20w-2007", "20\" LCD 1680x1050", 2007, 1680, 1050 },
      0x0005, 2007, 20, 3, 47, 30, 0xEA,
      { 0xAF, 0xCF, 0x00 },
      { 0xB3, 0x00,  0x95, 0x00,  0x81, 0x80,  0x81, 0x40,  0x71, 0x4F,  NOSTD, NOSTD, NOSTD },
      { 11900, 1680, 160, 48, 32, 1050, 30, 3, 6, 0x1A }, 474, 296,
      56, 76, 30, 83, 15, "OSA 20 WIDE", TRUE },
};
#define NMODELS (sizeof k_models / sizeof k_models[0])

UINT32 monitor_model_count(void) { return (UINT32)NMODELS; }
const monitor_model_info_t *monitor_model_at(UINT32 i) { return i < NMODELS ? &k_models[i].info : 0; }

static int eq_ci(const char *a, const char *b)
{
    for (; *a && *b; a++, b++)
        if ((*a | 0x20) != (*b | 0x20)) return 0;
    return *a == *b;
}

INT32 monitor_model_find(const char *v)
{
    if (!v || !v[0]) v = MONITOR_MODEL_DEFAULT;
    if (eq_ci(v, MONITOR_HOST)) return MONITOR_FIND_HOST;
    for (UINT32 i = 0; i < NMODELS; i++)
        if (eq_ci(v, k_models[i].info.name)) return (INT32)i;
    return MONITOR_FIND_FILE;
}

BOOLEAN monitor_model_edid(UINT32 i, UINT8 e[128])
{
    if (i >= NMODELS || !k_models[i].info.pref_w) return 0;
    const model_t *m = &k_models[i];
    const dtd_t *t = &m->dtd;
    UINT32 k, p = 0;
    for (k = 0; k < 128; k++) e[k] = 0;
    for (k = 1; k < 7; k++) e[k] = 0xFF;
    e[8] = 0x3E; e[9] = 0x61;                                       /* «OSA» */
    e[10] = (UINT8)m->product; e[11] = (UINT8)(m->product >> 8);
    e[16] = m->week; e[17] = (UINT8)(m->year - 1990);
    e[18] = 1; e[19] = m->rev;
    e[20] = 0x0E;                                                   /* analog; separate, composite, on-green sync */
    e[21] = m->hcm; e[22] = m->vcm; e[23] = 120;                    /* gamma 2.2 */
    e[24] = m->features;
    static const UINT8 chroma[10] = { 0x81, 0xF1, 0xA3, 0x57, 0x53, 0x9F, 0x27, 0x0A, 0x50, 0x00 };   /* as 86Box */
    for (k = 0; k < 10; k++) e[25 + k] = chroma[k];
    for (k = 0; k < 3; k++) e[35 + k] = m->est[k];
    for (k = 0; k < 16; k++) e[38 + k] = m->std[k];
    p = 54;                                                         /* the preferred timing */
    e[p + 0] = (UINT8)t->pclk10k; e[p + 1] = (UINT8)(t->pclk10k >> 8);
    e[p + 2] = (UINT8)t->ha; e[p + 3] = (UINT8)t->hb; e[p + 4] = (UINT8)(((t->ha >> 8) << 4) | (t->hb >> 8));
    e[p + 5] = (UINT8)t->va; e[p + 6] = (UINT8)t->vb; e[p + 7] = (UINT8)(((t->va >> 8) << 4) | (t->vb >> 8));
    e[p + 8] = (UINT8)t->hfp; e[p + 9] = (UINT8)t->hsw;
    e[p + 10] = (UINT8)(((t->vfp & 15) << 4) | (t->vsw & 15));
    e[p + 11] = (UINT8)(((t->hfp >> 8) << 6) | ((t->hsw >> 8) << 4) | ((t->vfp >> 4) << 2) | (t->vsw >> 4));
    e[p + 12] = (UINT8)m->hmm; e[p + 13] = (UINT8)m->vmm; e[p + 14] = (UINT8)(((m->hmm >> 8) << 4) | (m->vmm >> 8));
    e[p + 17] = t->flags;
    p = 72;                                                         /* range limits · default GTF */
    e[p + 3] = 0xFD; e[p + 5] = m->vmin; e[p + 6] = m->vmax; e[p + 7] = m->hmin; e[p + 8] = m->hmax; e[p + 9] = m->pclk10m;
    e[p + 11] = 0x0A; for (k = 12; k < 18; k++) e[p + k] = 0x20;
    p = 90;                                                         /* name */
    e[p + 3] = 0xFC;
    for (k = 0; k < 13 && m->mname[k]; k++) e[p + 5 + k] = (UINT8)m->mname[k];
    if (k < 13) e[p + 5 + k++] = 0x0A;
    for (; k < 13; k++) e[p + 5 + k] = 0x20;
    p = 108;                                                        /* dummy descriptor */
    if (m->dummy4) e[p + 3] = 0x10;
    UINT8 sum = 0;
    for (k = 0; k < 127; k++) sum = (UINT8)(sum + e[k]);
    e[127] = (UINT8)(0u - sum);
    return 1;
}

/* ---- §host-mon — a host monitor fitted to the card ------------------------------------------------- */

typedef struct { UINT16 w, h; } wh_t;
/* the sizes a fitted monitor may prefer when the panel's own is past the card (period and VESA sizes) */
static const wh_t k_sizes[] = {
    { 640, 480 }, { 800, 600 }, { 1024, 768 }, { 1152, 864 }, { 1280, 720 }, { 1280, 768 }, { 1280, 800 },
    { 1280, 960 }, { 1280, 1024 }, { 1360, 768 }, { 1366, 768 }, { 1400, 1050 }, { 1440, 900 }, { 1600, 900 },
    { 1600, 1200 }, { 1680, 1050 }, { 1920, 1080 }, { 1920, 1200 }, { 2048, 1152 }, { 2048, 1536 },
    { 2560, 1080 }, { 2560, 1440 }, { 2560, 1600 },
};
#define NSIZES (sizeof k_sizes / sizeof k_sizes[0])

static UINT32 adiff(UINT32 a, UINT32 b) { return a > b ? a - b : b - a; }

/* EDID 1.3 standard-timing aspect code · 4 = not one */
static UINT32 std_aspect(UINT32 w, UINT32 h)
{
    if (h * 16 == w * 10) return 0;
    if (h * 4 == w * 3)   return 1;
    if (h * 5 == w * 4)   return 2;
    if (h * 16 == w * 9)  return 3;
    return 4;
}

/* VESA CVT reduced blanking (v1) at 60 Hz — what an LCD of the period lists */
static void cvt_rb(UINT32 w, UINT32 h, dtd_t *t)
{
    UINT32 vsync = std_aspect(w, h) == 1 ? 4 : std_aspect(w, h) == 3 ? 5 : std_aspect(w, h) == 0 ? 6
                 : std_aspect(w, h) == 2 ? 7 : 10;
    UINT32 vbi = 1380u * h / 48620u + 1u;           /* ⌊460 µs / ((1/60 s − 460 µs) / h)⌋ + 1 */
    if (vbi < 3u + vsync + 6u) vbi = 3u + vsync + 6u;
    UINT32 th = w + 160u, tv = h + vbi;
    UINT32 p = (UINT32)((60ull * th * tv) / 10000u);
    p -= p % 25u;                                   /* 0.25 MHz steps */
    t->pclk10k = (UINT16)p;
    t->ha = (UINT16)w; t->hb = 160; t->hfp = 48; t->hsw = 32;
    t->va = (UINT16)h; t->vb = (UINT16)vbi; t->vfp = 3; t->vsw = (UINT16)vsync;
    t->flags = 0x1A;                                /* H+ V− */
}

/* a display descriptor of the host block (0xFC name · 0xFF serial) · NULL = none */
static const UINT8 *host_desc(const UINT8 *e, UINT8 tag)
{
    for (UINT32 p = 54; p < 126; p += 18)
        if (!e[p] && !e[p + 1] && !e[p + 2] && e[p + 3] == tag) return e + p;
    return 0;
}

BOOLEAN monitor_fit_edid(const UINT8 e0[128], UINT16 max_w, UINT16 max_h, UINT8 e[128], UINT16 *ow, UINT16 *oh)
{
    static const UINT8 hdr[8] = { 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0 };
    UINT32 k, p;
    for (k = 0; k < 8; k++) if (e0[k] != hdr[k]) return 0;
    if (!(e0[54] | e0[55])) return 0;                               /* no preferred timing */
    UINT32 nw = e0[56] | ((e0[58] & 0xF0u) << 4), nh = e0[59] | ((e0[61] & 0xF0u) << 4);
    if (!nw || !nh) return 0;
    UINT32 hmm = e0[66] | ((e0[68] & 0xF0u) << 4), vmm = e0[67] | ((e0[68] & 0x0Fu) << 8);

    /* the size: the panel's own when the card shows it, else the largest the card shows at the panel's
     * aspect (within 2 %), else the nearest aspect */
    UINT32 tw = nw, th = nh;
    if (nw > max_w || nh > max_h) {
        INT32 best = -1;
        UINT32 bd = 0xFFFFFFFFu, ba = 0;
        for (k = 0; k < NSIZES; k++) {
            UINT32 w = k_sizes[k].w, h = k_sizes[k].h;
            if (w > max_w || h > max_h) continue;
            UINT32 d = adiff(w * nh, h * nw) * 1000u / (h * nw);    /* ‰ of the panel's aspect */
            if (d <= 20) d = 0;
            if (d < bd || (d == bd && w * h > ba)) { best = (INT32)k; bd = d; ba = w * h; }
        }
        if (best < 0) return 0;
        tw = k_sizes[best].w; th = k_sizes[best].h;
    }

    for (k = 0; k < 128; k++) e[k] = 0;
    for (k = 0; k < 8; k++) e[k] = hdr[k];
    for (k = 8; k < 18; k++) e[k] = e0[k];                          /* maker · product · serial · week · year */
    e[18] = 1; e[19] = 3;
    e[20] = 0x0E;                                                   /* analog — our cards have a VGA connector */
    e[21] = e0[21]; e[22] = e0[22];
    if (!e[21] && hmm) e[21] = (UINT8)((hmm + 5) / 10);
    if (!e[22] && vmm) e[22] = (UINT8)((vmm + 5) / 10);
    e[23] = e0[23] ? e0[23] : 120;
    e[24] = 0xEA;                                                   /* DPMS standby · suspend · off · RGB · preferred */
    for (k = 25; k < 35; k++) e[k] = e0[k];                         /* its colours */
    if (tw >= 640 && th >= 480)  e[35] |= 0x20;                     /* established: 640x480@60 */
    if (tw >= 800 && th >= 600)  e[35] |= 0x01;                     /* 800x600@60 */
    if (tw >= 1024 && th >= 768) e[36] |= 0x08;                     /* 1024x768@60 */
    p = 38;                                                         /* standard timings, largest first */
    for (k = NSIZES; k-- > 0 && p < 54; ) {
        UINT32 w = k_sizes[k].w, h = k_sizes[k].h, a = std_aspect(w, h);
        if (w > tw || h > th || a > 3 || w % 8 || w > 2288 || w < 256) continue;
        if ((w == 640 && h == 480) || (w == 800 && h == 600) || (w == 1024 && h == 768)) continue;
        e[p++] = (UINT8)(w / 8 - 31); e[p++] = (UINT8)(a << 6);     /* 60 Hz */
    }
    for (; p < 54; p += 2) { e[p] = 1; e[p + 1] = 1; }

    dtd_t t;
    cvt_rb(tw, th, &t);
    p = 54;
    e[p + 0] = (UINT8)t.pclk10k; e[p + 1] = (UINT8)(t.pclk10k >> 8);
    e[p + 2] = (UINT8)t.ha; e[p + 3] = (UINT8)t.hb; e[p + 4] = (UINT8)(((t.ha >> 8) << 4) | (t.hb >> 8));
    e[p + 5] = (UINT8)t.va; e[p + 6] = (UINT8)t.vb; e[p + 7] = (UINT8)(((t.va >> 8) << 4) | (t.vb >> 8));
    e[p + 8] = (UINT8)t.hfp; e[p + 9] = (UINT8)t.hsw;
    e[p + 10] = (UINT8)(((t.vfp & 15) << 4) | (t.vsw & 15));
    e[p + 11] = (UINT8)(((t.hfp >> 8) << 6) | ((t.hsw >> 8) << 4) | ((t.vfp >> 4) << 2) | (t.vsw >> 4));
    e[p + 12] = (UINT8)hmm; e[p + 13] = (UINT8)vmm; e[p + 14] = (UINT8)(((hmm >> 8) << 4) | (vmm >> 8));
    e[p + 17] = t.flags;
    p = 72;                                                         /* range limits · default GTF */
    UINT32 khz = (UINT32)t.pclk10k * 10u / (tw + 160u) + 1u;
    e[p + 3] = 0xFD; e[p + 5] = 56; e[p + 6] = 76; e[p + 7] = 30;
    e[p + 8] = (UINT8)(khz < 31 ? 31 : khz > 255 ? 255 : khz);
    e[p + 9] = (UINT8)((t.pclk10k + 999u) / 1000u + 1u);
    e[p + 11] = 0x0A; for (k = 12; k < 18; k++) e[p + k] = 0x20;
    const UINT8 *nm = host_desc(e0, 0xFC), *sn = host_desc(e0, 0xFF);
    p = 90;                                                         /* its name */
    e[p + 3] = 0xFC;
    if (nm) for (k = 5; k < 18; k++) e[p + k] = nm[k];
    else {
        static const char dflt[] = "Host Monitor\n";
        for (k = 0; k < 13; k++) e[p + 5 + k] = (UINT8)dflt[k];
    }
    p = 108;                                                        /* its serial string · else dummy */
    if (sn) for (k = 3; k < 18; k++) e[p + k] = sn[k];
    else e[p + 3] = 0x10;
    UINT8 sum = 0;
    for (k = 0; k < 127; k++) sum = (UINT8)(sum + e[k]);
    e[127] = (UINT8)(0u - sum);
    *ow = (UINT16)tw; *oh = (UINT16)th;
    return 1;
}
