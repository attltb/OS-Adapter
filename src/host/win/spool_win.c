/*
 * host/win/spool_win.c — §win-prt: the Windows print spooler for the guest printer's host output
 * (host/win/prt_host_win.c is the prt_host.h side · docs/device/DESIGN-SERIAL-LPT.md §8.6 · DESIGN-WINDOWS-PORT 3 단계).
 *
 * The CUPS of Windows: every printer Windows has (local, network, USB — each with its driver, installed by the user
 * as Windows does it).  A job reaches it as pages: the job's PWG raster (8-bit gray — prt_doc.c, the same file an
 * IPP Everywhere printer gets) is decoded here and each page drawn with StretchDIBits over the printer's page, so any
 * driver takes it (a raw PDF would need a printer that reads PDF itself).
 * OSA_PRT_WIN_OUTPUT=<file>: the spooler writes the job there instead of sending it (DOCINFO.lpszOutput — tests,
 * «Microsoft Print to PDF» without its Save dialog).
 */
#include <windows.h>
#include <winspool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

static void u8(const wchar_t *w, char *out, size_t cap)
{
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL) && cap) out[0] = 0;
}

/* the printers: names (UTF-8) into names[i][cap] · how many */
int osa_win_printers(char (*names)[96], int max, int *def)
{
    DWORD need = 0, n = 0;
    *def = -1;
    EnumPrintersW(PRINTER_ENUM_LOCAL | PRINTER_ENUM_CONNECTIONS, NULL, 4, NULL, 0, &need, &n);
    if (!need) return 0;
    PRINTER_INFO_4W *p = malloc(need);
    if (!p || !EnumPrintersW(PRINTER_ENUM_LOCAL | PRINTER_ENUM_CONNECTIONS, NULL, 4, (LPBYTE)p, need, &need, &n)) {
        free(p);
        return 0;
    }
    wchar_t dn[256];
    DWORD dl = 256;
    if (!GetDefaultPrinterW(dn, &dl)) dn[0] = 0;
    int k = 0;
    for (DWORD i = 0; i < n && k < max; i++) {
        u8(p[i].pPrinterName, names[k], 96);
        if (dn[0] && !wcscmp(dn, p[i].pPrinterName)) *def = k;
        k++;
    }
    free(p);
    return k;
}

static uint32_t be32(const uint8_t *b, int o) { return (uint32_t)b[o] << 24 | (uint32_t)b[o + 1] << 16 | (uint32_t)b[o + 2] << 8 | b[o + 3]; }

/* one PWG raster page body → 8-bit gray rows (4-byte padded for the DIB) · 0 = ok */
static int pwg_decode(FILE *f, unsigned W, unsigned H, uint8_t *dib, unsigned stride)
{
    uint8_t *line = malloc(W ? W : 1);
    if (!line) return -1;
    for (unsigned y = 0; y < H; ) {
        int rep = fgetc(f);
        if (rep == EOF) { free(line); return -1; }
        for (unsigned x = 0; x < W; ) {
            int c = fgetc(f);
            if (c == EOF) { free(line); return -1; }
            if (c <= 127) {                                /* the next pixel c+1 times */
                int v = fgetc(f);
                if (v == EOF) { free(line); return -1; }
                for (int r = 0; r <= c && x < W; r++) line[x++] = (uint8_t)v;
            } else {                                       /* 257-c literal pixels */
                for (int r = 0; r < 257 - c && x < W; r++) { int v = fgetc(f); if (v == EOF) { free(line); return -1; } line[x++] = (uint8_t)v; }
            }
        }
        for (int r = 0; r <= rep && y < H; r++, y++)
            memcpy(dib + (size_t)(H - 1 - y) * stride, line, W);    /* bottom-up DIB */
    }
    free(line);
    return 0;
}

/* print `file` (PWG raster) on printer `name` (UTF-8) as job `title` · 0 = handed to the spooler, else err says why */
int osa_win_print_pwg(const char *name, const char *file, const char *title, char *err, size_t cap)
{
    wchar_t wn[256], wt[128], wo[MAX_PATH];
    MultiByteToWideChar(CP_UTF8, 0, name, -1, wn, 256);
    MultiByteToWideChar(CP_UTF8, 0, title, -1, wt, 128);
    const char *out = getenv("OSA_PRT_WIN_OUTPUT");
    if (out && *out) MultiByteToWideChar(CP_UTF8, 0, out, -1, wo, MAX_PATH);
    FILE *f = fopen(file, "rb");
    if (!f) { snprintf(err, cap, "cannot read %s", file); return -1; }
    char sync[4];
    if (fread(sync, 1, 4, f) != 4 || memcmp(sync, "RaS2", 4)) { fclose(f); snprintf(err, cap, "not a PWG raster file"); return -1; }
    HDC dc = CreateDCW(L"WINSPOOL", wn, NULL, NULL);
    if (!dc) { fclose(f); snprintf(err, cap, "Windows cannot open the printer (error %lu)", GetLastError()); return -1; }
    DOCINFOW di = { .cbSize = sizeof di, .lpszDocName = wt, .lpszOutput = (out && *out) ? wo : NULL };
    int rc = -1, pages = 0;
    if (StartDocW(dc, &di) <= 0) { snprintf(err, cap, "the spooler refused the job (error %lu)", GetLastError()); goto done; }
    for (;;) {
        uint8_t hd[1796];
        size_t got = fread(hd, 1, sizeof hd, f);
        if (got == 0) break;
        if (got != sizeof hd || memcmp(hd, "PwgRaster", 9)) { snprintf(err, cap, "page %d: bad PWG header", pages + 1); goto abort; }
        unsigned dpi = be32(hd, 276), W = be32(hd, 372), H = be32(hd, 376);
        if (!dpi || !W || !H || be32(hd, 384) != 8) { snprintf(err, cap, "page %d: not 8-bit gray", pages + 1); goto abort; }
        unsigned stride = (W + 3) & ~3u;
        uint8_t *dib = calloc((size_t)stride, H);
        if (!dib || pwg_decode(f, W, H, dib, stride) != 0) { free(dib); snprintf(err, cap, "page %d: short PWG data", pages + 1); goto abort; }
        struct { BITMAPINFOHEADER h; RGBQUAD pal[256]; } bi = { 0 };
        bi.h.biSize = sizeof bi.h; bi.h.biWidth = (LONG)W; bi.h.biHeight = (LONG)H; bi.h.biPlanes = 1;
        bi.h.biBitCount = 8; bi.h.biCompression = BI_RGB; bi.h.biClrUsed = 256;
        for (int i = 0; i < 256; i++) bi.pal[i].rgbRed = bi.pal[i].rgbGreen = bi.pal[i].rgbBlue = (BYTE)i;
        StartPage(dc);
        /* the sheet's own size at the printer's resolution, placed at the paper's corner (the printable area is
         * offset by the unprintable margin: PHYSICALOFFSET) */
        int px = GetDeviceCaps(dc, LOGPIXELSX), py = GetDeviceCaps(dc, LOGPIXELSY);
        int ox = GetDeviceCaps(dc, PHYSICALOFFSETX), oy = GetDeviceCaps(dc, PHYSICALOFFSETY);
        int dw = (int)((uint64_t)W * px / dpi), dh = (int)((uint64_t)H * py / dpi);
        SetStretchBltMode(dc, HALFTONE);
        SetBrushOrgEx(dc, 0, 0, NULL);
        StretchDIBits(dc, -ox, -oy, dw, dh, 0, 0, (int)W, (int)H, dib, (BITMAPINFO *)&bi, DIB_RGB_COLORS, SRCCOPY);
        EndPage(dc);
        free(dib);
        pages++;                                           /* (one sync word for the file — none between pages) */
    }
    if (!pages) { snprintf(err, cap, "no pages"); goto abort; }
    EndDoc(dc);
    rc = 0;
    goto done;
abort:
    AbortDoc(dc);
done:
    DeleteDC(dc);
    fclose(f);
    return rc;
}
