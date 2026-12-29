/*
 * host/win/gles_win.c — §win-gles: the GLES functions of the graphics driver's context (host/win/include/GLES3/gl3.h).
 */
#include <SDL.h>
#include <stdio.h>
#include "GLES3/gl3.h"

#define OSA_GLES_DEF(t, n) t osa_##n;
OSA_GLES_FUNCS(OSA_GLES_DEF)
#undef OSA_GLES_DEF

int osa_gles_load(void)
{
    int missing = 0;
#define OSA_GLES_GET(t, n) \
    if (!(osa_##n = (t)SDL_GL_GetProcAddress(#n))) { printf("[gles] the driver has no %s\n", #n); missing++; }
    OSA_GLES_FUNCS(OSA_GLES_GET)
#undef OSA_GLES_GET
    return missing;
}
