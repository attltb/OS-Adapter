/* egl_card.h — §pt-gpu: which graphics card the pass-through draws with, on a computer with more than one.
 * Shared by the OpenGL pass-through (guest/glidept/mesapt_cntx.c) and the Glide library (tools/glide-host · C++).
 *
 * A context without a window names no card, and Mesa then opens the first one drmGetDevices lists — the order /dev/dri
 * reads back, nothing to do with speed or monitors.  On a Ryzen 7745 + RX 9060 XT that was the CPU's own graphics.
 * Ours: the card a monitor is connected to, then the one the firmware booted on — the one the desktop and our own window
 * (or the appliance's screen, §multi-gpu) use.  One card · no monitor anywhere · it will not open → EGL_NO_DISPLAY: the
 * caller goes the old way.  PT_GPU=/dev/dri/renderD<n> names the card · PT_GPU=0 = the old way. */
#ifndef OSA_EGL_CARD_H
#define OSA_EGL_CARD_H
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int egl_card_sysfs(const char *path, const char *want)      /* the file starts with want */
{
    char b[16] = "";
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    if (!fgets(b, sizeof b, f)) b[0] = 0;
    fclose(f);
    return !strncmp(b, want, strlen(want));
}
static int egl_card_rank(const char *card)                          /* "card1": 2 = a monitor · +1 = the boot screen */
{
    char p[512];
    int rank = 0;
    const size_t n = strlen(card);
    snprintf(p, sizeof p, "/sys/class/drm/%s/device/boot_vga", card);
    if (egl_card_sysfs(p, "1")) rank = 1;
    DIR *d = opendir("/sys/class/drm");
    if (!d) return rank;
    for (struct dirent *e; (e = readdir(d)); ) {
        if (strncmp(e->d_name, card, n) || e->d_name[n] != '-') continue;
        snprintf(p, sizeof p, "/sys/class/drm/%s/status", e->d_name);
        if (egl_card_sysfs(p, "connected")) { rank |= 2; break; }
    }
    closedir(d);
    return rank;
}
/* an initialized display on that card with desktop OpenGL, its render node in node[] — or EGL_NO_DISPLAY */
static EGLDisplay egl_card_display(char *node, size_t cap)
{
    const char *env = getenv("PT_GPU");
    PFNEGLQUERYDEVICESEXTPROC list = (PFNEGLQUERYDEVICESEXTPROC)eglGetProcAddress("eglQueryDevicesEXT");
    PFNEGLQUERYDEVICESTRINGEXTPROC str = (PFNEGLQUERYDEVICESTRINGEXTPROC)eglGetProcAddress("eglQueryDeviceStringEXT");
    PFNEGLGETPLATFORMDISPLAYEXTPROC gpd = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDeviceEXT dev[16], pick = EGL_NO_DEVICE_EXT;
    EGLint n = 0, cards = 0, major, minor, nc = 0;
    int best = 0;
    node[0] = 0;
    if (env && !strcmp(env, "0")) return EGL_NO_DISPLAY;
    if (env && !*env) env = NULL;
    if (!list || !str || !gpd || !list(16, dev, &n)) return EGL_NO_DISPLAY;
    for (EGLint i = 0; i < n; i++) {
        const char *ext = str(dev[i], EGL_EXTENSIONS);
        if (!ext || !strstr(ext, "EGL_EXT_device_drm_render_node")) continue;      /* software */
        const char *card = str(dev[i], EGL_DRM_DEVICE_FILE_EXT), *rn = str(dev[i], EGL_DRM_RENDER_NODE_FILE_EXT);
        const char *base = card ? strrchr(card, '/') : NULL;
        if (!base || !rn) continue;
        cards++;
        const int rank = env ? (strcmp(env, rn) ? 0 : 4) : egl_card_rank(base + 1);
        if (rank > best) { best = rank; pick = dev[i]; snprintf(node, cap, "%s", rn); }
    }
    if (pick == EGL_NO_DEVICE_EXT || (cards < 2 && !env)) return EGL_NO_DISPLAY;
    EGLDisplay d = gpd(EGL_PLATFORM_DEVICE_EXT, pick, NULL);
    if (d == EGL_NO_DISPLAY || !eglInitialize(d, &major, &minor)) return EGL_NO_DISPLAY;
    static const EGLint want[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_NONE };
    EGLConfig c;
    if (!eglChooseConfig(d, want, &c, 1, &nc) || nc < 1) { eglTerminate(d); return EGL_NO_DISPLAY; }
    return d;
}
#endif
