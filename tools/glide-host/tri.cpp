#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sdk2_glide.h"
extern "C" int osaGlideReadFront(void *dst, int pitch, int *w, int *h);
extern "C" void setConfig(FxU32 flags, void *magic);
int main(int argc, char **argv) {
    setConfig(0x80, 0);
    grGlideInit();
    GrHwConfiguration hw; grSstQueryHardware(&hw);
    printf("boards %d type %d fbRam %d\n", hw.num_sst, hw.SSTs[0].type, hw.SSTs[0].sstBoard.VoodooConfig.fbRam);
    grSstSelect(0);
    if (!grSstWinOpen(0, GR_RESOLUTION_640x480, GR_REFRESH_60Hz, GR_COLORFORMAT_ARGB, GR_ORIGIN_UPPER_LEFT, 2, 1)) { puts("winopen failed"); return 1; }
    grColorCombine(GR_COMBINE_FUNCTION_LOCAL, GR_COMBINE_FACTOR_NONE, GR_COMBINE_LOCAL_ITERATED, GR_COMBINE_OTHER_NONE, FXFALSE);
    for (int f = 0; f < 2; f++) {
        grBufferClear(f ? 0x00203040 : 0x00400000, 0, GR_WDEPTHVALUE_FARTHEST);
        GrVertex v[3]; memset(v, 0, sizeof v);
        v[0].x = 320; v[0].y = 60;  v[0].r = 255; v[0].oow = 1;
        v[1].x = 560; v[1].y = 420; v[1].g = 255; v[1].oow = 1;
        v[2].x = 80;  v[2].y = 420; v[2].b = 255; v[2].oow = 1;
        grDrawTriangle(&v[0], &v[1], &v[2]);
        grBufferSwap(1);
    }
    int w, h; osaGlideReadFront(0, 0, &w, &h);
    unsigned char *px = (unsigned char *)malloc(w * h * 4); osaGlideReadFront(px, w * 4, &w, &h);
    FILE *fp = fopen(argv[1], "wb"); fprintf(fp, "P6\n%d %d\n255\n", w, h);
    for (int i = 0; i < w * h; i++) { fputc(px[i*4+2], fp); fputc(px[i*4+1], fp); fputc(px[i*4+0], fp); }
    fclose(fp); printf("%dx%d centre %02x%02x%02x corner %02x%02x%02x\n", w, h, px[(240*w+320)*4+2], px[(240*w+320)*4+1], px[(240*w+320)*4], px[2], px[1], px[0]);
    grSstWinClose(); grGlideShutdown(); return 0;
}
