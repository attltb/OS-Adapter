/*
 * tools/avlib.c — dlopen the video-capture libraries on first use (avlib.h · §avlib).
 */
#define AVLIB_IMPL
#include "tools/avlib.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>

#define AVLIB_DEF(L, n) __typeof__(n) *avl_##n;
AVLIB_LIST(AVLIB_DEF)

#define AVLIB_STR2(x) #x
#define AVLIB_STR(x)  AVLIB_STR2(x)

/* SONAMEs of the build's headers — a different major is a different ABI. */
#ifdef _WIN32
/* §win-vidcap: the DLLs that ship next to osa-vmm.exe (tools/win-vmm-build.sh) — FFmpeg = our own small build
 * (tools/ffmpeg-win) · x264 · FLAC (+ libogg · libwinpthread) = MSYS2 ucrt64.  LoadLibrary looks in the exe's folder
 * first. */
#define SO_AVUTIL   "avutil-"   AVLIB_STR(LIBAVUTIL_VERSION_MAJOR)   ".dll"
#define SO_AVCODEC  "avcodec-"  AVLIB_STR(LIBAVCODEC_VERSION_MAJOR)  ".dll"
#define SO_AVFORMAT "avformat-" AVLIB_STR(LIBAVFORMAT_VERSION_MAJOR) ".dll"
#define SO_X264     "libx264-"  AVLIB_STR(X264_BUILD)                ".dll"
#define SO_FLAC     "libFLAC.dll"
#else
#define SO_AVUTIL   "libavutil.so."   AVLIB_STR(LIBAVUTIL_VERSION_MAJOR)
#define SO_AVCODEC  "libavcodec.so."  AVLIB_STR(LIBAVCODEC_VERSION_MAJOR)
#define SO_AVFORMAT "libavformat.so." AVLIB_STR(LIBAVFORMAT_VERSION_MAJOR)
#define SO_X264     "libx264.so."     AVLIB_STR(X264_BUILD)
#define SO_FLAC     "libFLAC.so."     AVLIB_STR(FLAC_API_VERSION_CURRENT)      /* 1.4 = 12 · 1.5 = 14 */
#endif

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int  g_state;            /* 0 not tried · 1 loaded · -1 failed */
static char g_err[160];

static void *open_lib(const char *so)
{
    void *h = dlopen(so, RTLD_NOW | RTLD_GLOBAL);
    if (!h) snprintf(g_err, sizeof g_err, "video capture library %s not found", so);
    return h;
}

int avlib_load(char *err, size_t cap)
{
    pthread_mutex_lock(&g_lock);
    if (g_state == 0) {
        void *avutil = open_lib(SO_AVUTIL), *avcodec = avutil ? open_lib(SO_AVCODEC) : NULL;
        void *avformat = avcodec ? open_lib(SO_AVFORMAT) : NULL;
        void *x264 = avformat ? open_lib(SO_X264) : NULL, *flac = x264 ? open_lib(SO_FLAC) : NULL;
        g_state = flac ? 1 : -1;
        #define AVLIB_SYM(L, n) \
            if (g_state == 1) { \
                avl_##n = (__typeof__(n) *)dlsym(L, AVLIB_STR(n)); \
                if (!avl_##n) { snprintf(g_err, sizeof g_err, "video capture: %s missing", AVLIB_STR(n)); g_state = -1; } \
            }
        AVLIB_LIST(AVLIB_SYM)
        #undef AVLIB_SYM
    }
    int ok = g_state == 1;
    if (!ok && err && cap) snprintf(err, cap, "%s", g_err);
    pthread_mutex_unlock(&g_lock);
    return ok;
}
