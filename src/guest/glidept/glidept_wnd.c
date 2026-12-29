/*
 * glidept_wnd.c — X2 G3: qemu-3dfx's window glue (glidewnd.c + ui/sdl2.c's glide_* hooks) for our VMM.
 *
 * QEMU opens the Glide window on its UI thread and the guest polls 0xFB8 until it is up; here the Glide thread owns
 * the library and its (window-less, EGL) context, so grSstWinOpen / grSstWinClose run right away and 0xFB8 always
 * answers «ready» (0).  The picture goes out through glidept.c (ops): read the front buffer after a swap, show it in
 * place of the VGA while a window is open and pass-through is on (a real Voodoo's VGA pass-through relay).
 *
 * Options QEMU reads from a guest-pushed glide.cfg (ScaleWidth · FpsLimit · LfbHandler …) are left at their
 * defaults; what a Voodoo-era game needs is the stock behaviour.
 */
#include "q3dfx/q3dfx_osdep.h"
#include "q3dfx/glide2x_impl.h"
#include "glidept_exec.h"

static const glidept_wnd_ops_t *ops;
static int  opened;            /* grSstWinOpen succeeded, not yet closed */

void glidept_wnd_set_ops(const glidept_wnd_ops_t *o) { ops = o; }
int  glidept_wnd_fbram(void) { return 4; }

/* OSA_GLIDE_TRACE=1 — each Glide function once (stderr «wr2x_trace:») · =2 every call · OSA_GLIDE_FIFO_TRACE=1 the FIFO */
static int env_int(const char *n) { const char *v = getenv(n); return v ? atoi(v) : 0; }
int GRFifoTrace(void) { static int v = -1; if (v < 0) v = env_int("OSA_GLIDE_FIFO_TRACE"); return v; }
int GRFuncTrace(void) { static int v = -1; if (v < 0) v = env_int("OSA_GLIDE_TRACE"); return v; }
int glide_fpslimit(void) { return 0; }
/* OSA_GLIDE_VSYNCOFF=1 — qemu-3dfx's vsync-off option: grBufferSwap(n) is run as (0) and the wrapper's tick pacing
 * (reply 0xFE) is skipped · for throughput measurements; the default keeps the game's vsync request */
int glide_vsyncoff(void) { static int v = -1; if (v < 0) v = env_int("OSA_GLIDE_VSYNCOFF"); return v; }
int glide_lfbmerge(void) { return 0; }
int glide_lfbdirty(void) { return 0; }
int glide_lfbnoaux(void) { return 0; }
int glide_lfbmode(void)  { return 0; }          /* SPEC §5 — One-copy (shared LFB) only */
int glide_mapbufo(mapbufo_t *bufo, int add) { (void)bufo; (void)add; return 0; }

static const struct { int w, h; } tblRes[] = {
    { 320, 200 }, { 320, 240 }, { 400, 256 }, { 512, 384 }, { 640, 200 }, { 640, 350 }, { 640, 400 }, { 640, 480 },
    { 800, 600 }, { 960, 720 }, { 856, 480 }, { 512, 256 }, { 1024, 768 }, { 1280, 1024 }, { 1600, 1200 }, { 400, 300 },
};

void glide_winres(const int res, int *w, int *h)
{
    int r = (res >= 0 && res < (int)(sizeof tblRes / sizeof tblRes[0])) ? res : 7;
    *w = tblRes[r].w; *h = tblRes[r].h;
}

int stat_window(const int res, void *opaque) { (void)res; (void)opaque; return 0; }

void glide_renderer_stat(const int activate)
{
    if (ops && ops->shown) ops->shown(activate && opened);
}

void init_window(const int res, const char *wndTitle, void *opaque)
{
    (void)wndTitle;
#define WRAPPER_FLAG_QEMU 0x80
    window_cb *disp_cb = opaque;
    conf_glide2x(WRAPPER_FLAG_QEMU, 0);           /* full screen · no MSAA / sRGB / mipmap overrides */
    disp_cb->activate = 1;
    int w, h; glide_winres(res, &w, &h);
    uintptr_t wnd = ((uintptr_t)(h & 0x7FFF) << 16) | (uintptr_t)w;
    cwnd_glide2x(NULL, (void *)wnd, disp_cb);     /* grSstWinOpen on this thread → openglide's EGL platform */
    opened = disp_cb->GrContext != 0;
    if (ops && ops->shown) ops->shown(opened);
}

void fini_window(void *opaque)
{
    window_cb *disp_cb = opaque;
    disp_cb->activate = 0;
    if (opened) cwnd_glide2x(NULL, NULL, disp_cb);   /* grSstWinClose (FEnum 0 = the DLL unloads: the library out) */
    opened = 0;
    if (ops && ops->shown) ops->shown(0);
}

/* perfs.stat runs in processArgs of grBufferSwap — before the swap itself; glidept.c reads the front after the call. */
static void stat_swap(void) { if (ops && ops->swapped) ops->swapped(); }
static void stat_last(void) { }
void glidestat(PPERFSTAT s) { s->stat = stat_swap; s->last = stat_last; }
