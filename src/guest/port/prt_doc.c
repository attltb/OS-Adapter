/*
 * prt_doc.c — the guest printer's pages in the languages host printers take
 * (docs/device/DESIGN-SERIAL-LPT.md §8.6–8.7).  Input is always the model's
 * page: 8-bit palette indices + the palette, at its 360 dpi.
 *
 *   PWG raster  PWG 5102.4 — what IPP Everywhere requires.  8-bit gray at the
 *               printer's resolution.
 *   PCL         HP PCL 5 raster graphics, 1 bit at 300 dpi, compression mode 2
 *               (TIFF PackBits).  What nearly every laser and many inkjets of
 *               every age take over a plain USB cable.
 *   PostScript  Level 2: one 1-bit image per page through RunLengthDecode and
 *               ASCII85Decode (ASCII, so no channel has to be 8-bit clean).
 * PDF needs nothing here — prt_pdf.c writes it for every job anyway.
 */

#include "guest/port/prt_host.h"

#include <stdlib.h>
#include <string.h>

/* ---- shared ---- */

static void gray_lut(const uint8_t pal[768], uint8_t gray[256])
{
    for (int i = 0; i < 256; i++)
        gray[i] = (uint8_t)((pal[i * 3] * 30 + pal[i * 3 + 1] * 59 + pal[i * 3 + 2] * 11) / 100);
}

/* One row of the page resampled to dst_dpi, as gray (0 black .. 255 white). */
static void gray_row(const uint8_t *pixels, unsigned w, unsigned y, const unsigned *xs, unsigned W,
                     const uint8_t gray[256], unsigned src_dpi, unsigned dst_dpi, uint8_t *out)
{
    const uint8_t *src = pixels + (size_t)((uint64_t)y * src_dpi / dst_dpi) * w;
    for (unsigned x = 0; x < W; x++) out[x] = gray[src[xs[x]]];
}

/* PackBits (TIFF / PCL mode 2 / PostScript RunLengthDecode — the same code):
 * 0..127 = that many + 1 literal bytes follow, 129..255 = the next byte
 * 257 - n times.  Returns the encoded length (out needs n + n/128 + 1). */
static size_t packbits(const uint8_t *in, size_t n, uint8_t *out)
{
    size_t o = 0;
    for (size_t i = 0; i < n;) {
        size_t r = 1;
        while (i + r < n && r < 128 && in[i + r] == in[i]) r++;
        if (r > 1) { out[o++] = (uint8_t)(257 - r); out[o++] = in[i]; i += r; continue; }
        size_t l = 1;
        while (i + l < n && l < 128 && !(i + l + 1 < n && in[i + l] == in[i + l + 1])) l++;
        out[o++] = (uint8_t)(l - 1);
        memcpy(out + o, in + i, l); o += l; i += l;
    }
    return o;
}

static void pack_bits_row(const uint8_t *g, unsigned W, uint8_t *bits, BOOLEAN one_is_black)
{
    memset(bits, 0, (W + 7) / 8);
    for (unsigned x = 0; x < W; x++) {
        BOOLEAN black = g[x] < 128;
        if (black == one_is_black) bits[x >> 3] |= (uint8_t)(0x80 >> (x & 7));
    }
}

/* ---- PWG raster ---- */

static void be32(uint8_t *h, int off, uint32_t v)
{
    h[off] = v >> 24; h[off + 1] = v >> 16; h[off + 2] = v >> 8; h[off + 3] = (uint8_t)v;
}

static void pwg_page(FILE *f, const uint8_t *pixels, unsigned w, unsigned h,
                     const uint8_t pal[768], unsigned src_dpi, unsigned dst_dpi)
{
    uint8_t gray[256];
    gray_lut(pal, gray);
    unsigned W = (unsigned)((uint64_t)w * dst_dpi / src_dpi), H = (unsigned)((uint64_t)h * dst_dpi / src_dpi);
    double inw = (double)w / src_dpi, inh = (double)h / src_dpi;

    uint8_t hd[1796];
    memset(hd, 0, sizeof hd);
    strcpy((char *)hd, "PwgRaster");
    be32(hd, 276, dst_dpi); be32(hd, 280, dst_dpi);             /* HWResolution */
    be32(hd, 340, 1);                                           /* NumCopies */
    be32(hd, 352, (uint32_t)(inw * 72 + 0.5)); be32(hd, 356, (uint32_t)(inh * 72 + 0.5));   /* PageSize (pt) */
    be32(hd, 372, W); be32(hd, 376, H);                         /* cupsWidth · cupsHeight */
    be32(hd, 384, 8); be32(hd, 388, 8); be32(hd, 392, W);       /* bits/color · bits/pixel · bytes/line */
    be32(hd, 400, 18);                                          /* sgray */
    be32(hd, 420, 1);                                           /* NumColors */
    be32(hd, 456, 1); be32(hd, 460, 1);                         /* Cross/FeedTransform */
    strcpy((char *)hd + 1732, (inw > 8.2 && inw < 8.3) ? "iso_a4_210x297mm" : "na_letter_8.5x11in");
    fwrite(hd, 1, sizeof hd, f);

    uint8_t *line = malloc(W), *prev = malloc(W), *out = malloc(W * 2 + 2);
    unsigned *xs = malloc(W * sizeof *xs);
    if (!line || !prev || !out || !xs) { free(line); free(prev); free(out); free(xs); return; }
    for (unsigned x = 0; x < W; x++) xs[x] = (unsigned)((uint64_t)x * src_dpi / dst_dpi);
    /* PWG: a line-repeat byte, then runs — 0..127 = next pixel n+1 times,
     * 129..255 = 257-n literal pixels.  (Note: the opposite sense to PackBits.) */
    int have_prev = 0, rep = 0;
    #define FLUSH_LINE() do {                                                   \
        size_t o = 0; out[o++] = (uint8_t)rep;                                  \
        for (unsigned x = 0; x < W;) {                                          \
            unsigned r = 1;                                                     \
            while (x + r < W && r < 128 && prev[x + r] == prev[x]) r++;         \
            if (r > 1) { out[o++] = (uint8_t)(r - 1); out[o++] = prev[x]; x += r; continue; } \
            unsigned l = 1;                                                     \
            while (x + l < W && l < 128 && !(x + l + 1 < W && prev[x + l] == prev[x + l + 1])) l++; \
            out[o++] = (uint8_t)(257 - l); memcpy(out + o, prev + x, l); o += l; x += l; \
        }                                                                       \
        fwrite(out, 1, o, f);                                                   \
    } while (0)
    for (unsigned y = 0; y < H; y++) {
        gray_row(pixels, w, y, xs, W, gray, src_dpi, dst_dpi, line);
        if (have_prev && rep < 255 && !memcmp(line, prev, W)) { rep++; continue; }
        if (have_prev) FLUSH_LINE();
        memcpy(prev, line, W); have_prev = 1; rep = 0;
    }
    if (have_prev) FLUSH_LINE();
    #undef FLUSH_LINE
    free(xs); free(line); free(prev); free(out);
}

/* ---- PCL 5 raster ---- */

#define ESC "\x1b"
#define UEL ESC "%-12345X"

static void pcl_page(FILE *f, const uint8_t *pixels, unsigned w, unsigned h,
                     const uint8_t pal[768], unsigned src_dpi, unsigned dst_dpi)
{
    uint8_t gray[256];
    gray_lut(pal, gray);
    unsigned W = (unsigned)((uint64_t)w * dst_dpi / src_dpi), H = (unsigned)((uint64_t)h * dst_dpi / src_dpi);
    double inw = (double)w / src_dpi;
    /* Page size each page (A4 = 26, Letter = 2), portrait, no top margin, the
     * cursor to the logical page's top left, then raster graphics at 300 dpi. */
    fprintf(f, ESC "&l%dA" ESC "&l0O" ESC "&l0E" ESC "*t%uR" ESC "*r0F" ESC "*p0x0Y"
               ESC "*r%uS" ESC "*r1A" ESC "*b2M",
            (inw > 8.2 && inw < 8.3) ? 26 : 2, dst_dpi, W);
    unsigned bpr = (W + 7) / 8;
    uint8_t *g = malloc(W), *bits = malloc(bpr), *pk = malloc(bpr + bpr / 128 + 2);
    unsigned *xs = malloc(W * sizeof *xs);
    if (!g || !bits || !pk || !xs) { free(g); free(bits); free(pk); free(xs); return; }
    for (unsigned x = 0; x < W; x++) xs[x] = (unsigned)((uint64_t)x * src_dpi / dst_dpi);
    unsigned blank = 0;
    for (unsigned y = 0; y < H; y++) {
        gray_row(pixels, w, y, xs, W, gray, src_dpi, dst_dpi, g);
        pack_bits_row(g, W, bits, TRUE);
        unsigned n = bpr;
        while (n && !bits[n - 1]) n--;                   /* a row's missing tail is white */
        if (!n) { blank++; continue; }
        if (blank) { fprintf(f, ESC "*b%uY", blank); blank = 0; }   /* skip white rows */
        size_t pn = packbits(bits, n, pk);
        fprintf(f, ESC "*b%zuW", pn);
        fwrite(pk, 1, pn, f);
    }
    fputs(ESC "*rC\f", f);
    free(g); free(bits); free(pk); free(xs);
}

/* ---- PostScript ---- */

typedef struct { FILE *f; uint8_t q[4]; int nq, col; } a85_t;
static void a85_put(a85_t *a, uint8_t b)
{
    a->q[a->nq++] = b;
    if (a->nq < 4) return;
    uint32_t v = ((uint32_t)a->q[0] << 24) | ((uint32_t)a->q[1] << 16) | ((uint32_t)a->q[2] << 8) | a->q[3];
    if (!v) { fputc('z', a->f); a->col++; }
    else {
        char c[5];
        for (int i = 4; i >= 0; i--) { c[i] = (char)('!' + v % 85); v /= 85; }
        fwrite(c, 1, 5, a->f); a->col += 5;
    }
    a->nq = 0;
    if (a->col >= 72) { fputc('\n', a->f); a->col = 0; }
}
static void a85_end(a85_t *a)
{
    if (a->nq) {
        int n = a->nq;
        while (a->nq < 4) a->q[a->nq++] = 0;
        uint32_t v = ((uint32_t)a->q[0] << 24) | ((uint32_t)a->q[1] << 16) | ((uint32_t)a->q[2] << 8) | a->q[3];
        char c[5];
        for (int i = 4; i >= 0; i--) { c[i] = (char)('!' + v % 85); v /= 85; }
        fwrite(c, 1, (size_t)n + 1, a->f);
    }
    fputs("~>\n", a->f);
}

static void ps_page(FILE *f, const uint8_t *pixels, unsigned w, unsigned h,
                    const uint8_t pal[768], unsigned src_dpi, unsigned dst_dpi, unsigned pageno)
{
    uint8_t gray[256];
    gray_lut(pal, gray);
    unsigned W = (unsigned)((uint64_t)w * dst_dpi / src_dpi), H = (unsigned)((uint64_t)h * dst_dpi / src_dpi);
    double pw = (double)w * 72 / src_dpi, ph = (double)h * 72 / src_dpi;
    fprintf(f, "%%%%Page: %u %u\n<< /PageSize [%.2f %.2f] >> setpagedevice\n"
               "gsave %.2f %.2f scale\n"
               "%u %u 1 [%u 0 0 -%u 0 %u] currentfile /ASCII85Decode filter /RunLengthDecode filter image\n",
            pageno, pageno, pw, ph, pw, ph, W, H, W, H, H);
    unsigned bpr = (W + 7) / 8;
    uint8_t *g = malloc(W), *bits = malloc(bpr), *pk = malloc(bpr + bpr / 128 + 2);
    unsigned *xs = malloc(W * sizeof *xs);
    if (!g || !bits || !pk || !xs) { free(g); free(bits); free(pk); free(xs); return; }
    for (unsigned x = 0; x < W; x++) xs[x] = (unsigned)((uint64_t)x * src_dpi / dst_dpi);
    a85_t a = { .f = f };
    for (unsigned y = 0; y < H; y++) {
        gray_row(pixels, w, y, xs, W, gray, src_dpi, dst_dpi, g);
        pack_bits_row(g, W, bits, FALSE);                /* PostScript 1-bit gray: 1 = white */
        size_t pn = packbits(bits, bpr, pk);
        for (size_t i = 0; i < pn; i++) a85_put(&a, pk[i]);
    }
    a85_put(&a, 128);                                     /* RunLengthDecode EOD */
    a85_end(&a);
    fputs("grestore showpage\n", f);
    free(g); free(bits); free(pk); free(xs);
}

/* ---- the document ---- */

void prt_doc_begin(FILE *f, prt_fmt_t fmt, BOOLEAN pjl)
{
    switch (fmt) {
    case PRT_FMT_PWG: fwrite("RaS2", 1, 4, f); break;
    case PRT_FMT_PCL:
        if (pjl) fputs(UEL "@PJL ENTER LANGUAGE=PCL\r\n", f);
        fputs(ESC "E", f);
        break;
    case PRT_FMT_PS:
        if (pjl) fputs(UEL "@PJL ENTER LANGUAGE=POSTSCRIPT\r\n", f);
        fputs("%!PS-Adobe-3.0\n%%Creator: OS Adapter\n%%Pages: (atend)\n%%EndComments\n", f);
        break;
    default: break;
    }
}

void prt_doc_page(FILE *f, prt_fmt_t fmt, const uint8_t *pixels, unsigned w, unsigned h,
                  const uint8_t pal_rgb[768], unsigned src_dpi, unsigned dst_dpi, unsigned pageno)
{
    switch (fmt) {
    case PRT_FMT_PWG: pwg_page(f, pixels, w, h, pal_rgb, src_dpi, dst_dpi); break;
    case PRT_FMT_PCL: pcl_page(f, pixels, w, h, pal_rgb, src_dpi, dst_dpi); break;
    case PRT_FMT_PS:  ps_page(f, pixels, w, h, pal_rgb, src_dpi, dst_dpi, pageno); break;
    default: break;
    }
}

void prt_doc_end(FILE *f, prt_fmt_t fmt, BOOLEAN pjl, unsigned pages)
{
    switch (fmt) {
    case PRT_FMT_PCL:
        fputs(ESC "E", f);
        if (pjl) fputs(UEL, f);
        break;
    case PRT_FMT_PS:
        fprintf(f, "%%%%Trailer\n%%%%Pages: %u\n%%%%EOF\n", pages);
        if (pjl) fputs("\x04" UEL, f);
        break;
    default: break;
    }
}
