#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sdk2_glide.h"
extern "C" int osaGlideReadFront(void *dst, int pitch, int *w, int *h);
extern "C" void setConfig(FxU32 flags, void *magic);
/* §glide-yedge — a quad over the whole screen the way UT draws one (edges on pixel centres: 0.5 … W + 0.5,
 * snapped +3<<18).  A Voodoo fills every row and column: (y·16 + 7) >> 4.  Prints the counts; exit 1 if a row or column is short. */
int main() {
    setConfig(0x80, 0); grGlideInit(); GrHwConfiguration hw; grSstQueryHardware(&hw); grSstSelect(0);
    if (!grSstWinOpen(0, GR_RESOLUTION_640x480, GR_REFRESH_60Hz, GR_COLORFORMAT_ARGB, GR_ORIGIN_UPPER_LEFT, 2, 1)) return 1;
    grColorCombine(GR_COMBINE_FUNCTION_LOCAL, GR_COMBINE_FACTOR_NONE, GR_COMBINE_LOCAL_ITERATED, GR_COMBINE_OTHER_NONE, FXFALSE);
    const float S = float(3L << 18);
    grBufferClear(0x00ff0000, 0, GR_WDEPTHVALUE_FARTHEST);
    GrVertex v[4]; memset(v, 0, sizeof v);
    float xs[4] = {0.5f, 640.5f, 640.5f, 0.5f}, ys[4] = {0.5f, 0.5f, 480.5f, 480.5f};
    for (int i = 0; i < 4; i++) { v[i].x = xs[i] + S; v[i].y = ys[i] + S; v[i].r = v[i].g = v[i].b = 255; v[i].oow = 1; }
    grDrawPolygonVertexList(4, v);
    grBufferSwap(1);
    int w, h; osaGlideReadFront(0, 0, &w, &h);
    unsigned char *px = (unsigned char *)malloc(w * h * 4); osaGlideReadFront(px, w * 4, &w, &h);
    auto white = [&](int x, int y) { unsigned char *p = px + (y * w + x) * 4; return p[0] > 200 && p[1] > 200 && p[2] > 200; };
    int r0 = 0, r1 = 0, rl = 0, c0 = 0, cl = 0;
    for (int x = 0; x < w; x++) { r0 += white(x, 0); r1 += white(x, 1); rl += white(x, h - 1); }
    for (int y = 0; y < h; y++) { c0 += white(0, y); cl += white(w - 1, y); }
    printf("edge: %dx%d  filled: row0 %d/%d  row1 %d  row%d %d  col0 %d/%d  col%d %d\n", w, h, r0, w, r1, h - 1, rl, c0, h, w - 1, cl);
    int ok = r0 == w && r1 == w && rl == w && c0 == h && cl == h;
    grSstWinClose(); grGlideShutdown(); return ok ? 0 : 1;
}
