/*
 * src/host/drm.c — DRM-KMS host-display backend (FINAL tier)
 * (DESIGN-LINUX-KVM-PIVOT §5.1 fb.c TRANSFORM, §5.4 display, §5.5 phase 5a).
 *
 * The final (PID1/no-compositor) display backend, replacing the dev SDL window
 * (§5.4: dev=SDL, final=DRM-KMS).  Same present path above it (present.c →
 * compositor.c → postfx.c write into fb.draw); only the sink differs: postfx's
 * frame is copied into a DRM dumb buffer and shown with a vsync page-flip.
 *
 * Double-buffered: postfx draws our malloc backbuffer, fb_flush copies it to the
 * off-screen dumb buffer and drmModePageFlip swaps it in at vblank — tear-free,
 * and (per §5.4) the structural fix for the bare-metal GOP "scanline fill" since
 * the display controller scans out / the flip is atomic, not a CPU MMIO blit to
 * the live buffer.  First cut uses dumb buffers + CPU copy; GPU/GBM upload is a
 * later refinement (the dumb-buffer + page-flip path already removes the blit
 * bottleneck, §5.4).
 *
 * Needs DRM master — granted to the only DRM client on a VT (run as root under
 * PID1, or on a dev VT).  Under a running X/Wayland session another process
 * holds master, so the modeset fails and we fall back to headless (fb stays
 * uninitialized, guest still runs) — that's why dev uses SDL.  Linux-hosted,
 * excluded from the EFI build (SOURCES filter-out in the top Makefile).
 */
#define _GNU_SOURCE
#include "render/fb.h"
#include "render/postfx.h"
#include "render/present.h"        /* present_paint_no_flush — paint before modeset */
#include "host/drm_gl.h"           /* GBM/EGL scanout — GPU postfx path */
#include "render/gl_postfx.h"        /* §dual-head head 2 */
#include "config/setup_cfg.h"
#include "config/host_cfg.h"      /* the monitor host pick — DRM connector selection */
#include "tools/serial.h"     /* serial_printf -> in-memory log ring (Host Log) */
#include "tools/debug/debug_printf.h"   /* DBG_CLS_DRM */
#include "tools/tsc.h"        /* host_uptime_ms / host_vmm_elapsed_ms — boot timeline */

#include <GLES3/gl3.h>      /* 초기 GBM 프레임 clear */
#include <xf86drm.h>
#include <xf86drmMode.h>
#include "host/display_pref.h"
#include "host/drm_spare.h"
#include "host/drm_follow.h"        /* the other outputs: log console or off */
#include <drm.h>
#include <drm_mode.h>

#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <poll.h>
#include <errno.h>
#include <time.h>        /* clock_gettime — §submit-phase 는 커널 vblank 시각 기준 */
#include <string.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <time.h>

#define FRAME_BYTES 4

fb_state_t fb;

static int      drm_fd = -1;
static uint32_t g_crtc_id, g_conn_id;
static drmModeModeInfo g_mode;
/* §5.4.1 — does this axis actually deliver a consumer signal?  A driver that
 * refuses drmModePageFlip leaves us on the SetCrtc fallback, where no completion
 * event ever arrives; the presenter must then fall back to the time floor rather
 * than wait for a signal that cannot come.  Optimistic until proven otherwise,
 * and it recovers if a later flip succeeds. */
static int g_flip_supported = 1;

/* 강등은 조용하면 안 된다.  page-flip 이 있는 한 찢김은 «구조적으로» 불가능하지만
 * (더블 버퍼 + vblank 스왑 — fb_flush 참조), 거부되어 SetCrtc 폴백으로 떨어지는
 * 순간부터는 교체가 스캔아웃 도중에 일어날 수 있다.  그건 성능 저하가 아니라
 * **보장의 상실**이라 로그에 남긴다.  한 번만 — 매 프레임 울릴 일이 아니다. */
static void flip_unsupported_once(const char *why)
{
    static int shown;
    if (g_flip_supported && !shown) {
        shown = 1;
        serial_printf("[drm] ★page-flip 거부 (%a) — SetCrtc 폴백으로 강등한다.  "
                      "이 디스플레이에서는 (1) vblank 완료 이벤트가 없어 present 가 "
                      "시간 격자로 페이싱되고 (2) 스캔아웃 교체가 blank 밖에서 일어나 "
                      "찢김 방지가 없다.  DESIGN-LINUX-KVM-PIVOT.md §5.4.1\n", why);
    }
    g_flip_supported = 0;
}

struct dumb { uint32_t handle, fb_id, pitch; uint64_t size; uint8_t *map; };
static struct dumb g_buf[2];
static int g_front;              /* buffer index currently scanned out */
static int g_flip_pending;
static UINT64 g_flip_wait_since_ms;   /* flip_in_flight watchdog */
static UINT64 g_flips;           /* successful page-flips — DBG_CLASSES=DRM 가 60 회마다 한 줄
                                  * (vkms 헤드리스 검증 tools/test-drm-vkms.sh 의 판정) */

/* Two-phase display (§2.1), both phases going through the SAME acquisition:
 * pick_output() -> drmSetMaster -> modeset.  The phases differ only in WHICH DRM
 * device exists yet — the firmware's (simpledrm) early, the real GPU's once its
 * driver probes — never in how we choose or own the output.
 *
 * ★It used to draw phase 1 by mmap'ing /dev/fb0 and memcpy'ing into it, and that
 * broke the display contract two ways at once.  /dev/fb0 is fbcon's: the kernel
 * keeps printk-ing into the same pixels (console=tty0), so the POST and the boot
 * log interleaved — visible even with a single monitor.  And which output that
 * framebuffer lights is the firmware's choice, not pick_output()'s, so on a
 * multi-head machine the POST landed on whatever screen the firmware picked,
 * including one meant to be carrying the log.  Worse, /dev/fb0 is not reliably
 * even the firmware's device: appliance-init insmods every module before the VMM
 * runs, so if amdgpu/i915 has already probed, fb0 is the GPU's fbdev emulation,
 * which can span outputs.  Owning a DRM device removes all three: master
 * displaces fbcon from our CRTC, pick_output() picks the contracted connector,
 * and we never touch an output we were not given. */
/* §vt-graphics — once we own the CRTC, the VT in front goes to KD_GRAPHICS, as
 * Xorg / weston do.  In KD_TEXT fbcon keeps drawing whatever reaches the VT
 * (kernel printk on console=tty0; on the dev box run-on-vt.sh's tee of our own
 * log), and each redraw makes the fbdev damage worker do a BLOCKING atomic
 * commit (drm_atomic_helper_dirtyfb) that holds the modeset locks until the next
 * vblank.  Our page flip queues behind it: measured 10-31 with DRM_FLIP_STACK,
 * nearly every flip call held 6-15 ms in drm_modeset_lock, released ~1.5 ms
 * before the next vblank.  Only a VT we found in KD_TEXT is switched, and only
 * that one is put back at exit — and before reset.c's _exit / re-exec, which skip
 * atexit; the re-exec'd VMM switches it again (under X the VT is already KD_GRAPHICS and stays
 * X's). */
#include <linux/kd.h>
static int g_vt_fd = -1;
void host_vt_text_restore(void)          /* also from host/reset.c: _exit / execv skip atexit */
{
    if (g_vt_fd >= 0) { ioctl(g_vt_fd, KDSETMODE, KD_TEXT); close(g_vt_fd); g_vt_fd = -1; }
}
static void vt_graphics_on(void)
{
    static int done;
    if (done) return;
    done = 1;
    int fd = open("/dev/tty0", O_RDWR | O_CLOEXEC);      /* the VT in front */
    if (fd < 0) { serial_printf("[drm] §vt-graphics: /dev/tty0: %a\n", strerror(errno)); return; }
    int mode = -1;
    if (ioctl(fd, KDGETMODE, &mode) != 0 || mode != KD_TEXT) { close(fd); return; }
    if (ioctl(fd, KDSETMODE, KD_GRAPHICS) != 0) {
        serial_printf("[drm] §vt-graphics: KDSETMODE: %a\n", strerror(errno));
        close(fd); return;
    }
    g_vt_fd = fd;
    atexit(host_vt_text_restore);
    serial_printf("[drm] §vt-graphics: VT in KD_GRAPHICS (fbcon stops drawing; KD_TEXT back at exit)\n");
}

typedef enum { DISP_NONE, DISP_DRM } disp_mode_t;
static disp_mode_t g_disp;
static int g_on_firmware_dev;    /* the acquired device is simpledrm, not the GPU */
static int g_promoted;           /* renderer promotion done (or given up on) */
static volatile int g_want_drm;  /* set by host_display_promote() at the handoff */
/* Latched once the GPU device was acquired but couldn't be driven (no DRM
 * master / modeset denied — e.g. running under X, or not root on a VT).  Unlike
 * "driver not up yet" (drm_fd < 0, a transient retry), this won't self-heal this
 * session, so we stop retrying and run headless instead of re-failing the
 * modeset every present tick.  The guest keeps running; only the display is off. */
static int g_drm_giveup;
static int g_no_output;          /* …because no monitor was connected: that one does heal (§mon-follow) */

/* Boot-timing instrumentation for the efifb -> GPU handoff.  The retry count is
 * the honest measure of the wait: drm_bringup rescans /dev/dri on EVERY present
 * tick until the driver shows up, so a large count on one machine and ~0 on
 * another is exactly the portability signal we are after. */
static int  g_drm_tries;
static UINT64 g_flip_timeouts;   /* page-flip events that never arrived */
static char g_drv_name[32] = "?";
static int  g_drv_conns;

UINT32 fb_color_to_hw(UINT32 c) { return c; }   /* DRM_FORMAT_XRGB8888 == 0x00RRGGBB */

/* Dirty-line tracking for the backbuffer -> dumb-buffer copy.
 *
 * postfx already reports exactly the lines it drew (four call sites), and this
 * backend used to throw that away and copy the whole frame every flush.  On
 * hardware that hid: 5.76 MB at ~28 GB/s is ~200 us.  Under QEMU the same copy
 * takes ~16 ms — a smaller buffer, a hundred times slower per byte, because the
 * emulated VRAM is write-tracked and every page costs a fault.  That artefact
 * dominated present timing badly enough that QEMU could not be used to study it
 * at all, which is why the whole present investigation needed hardware.
 *
 * The buffers alternate, so a line drawn this frame must reach BOTH of them
 * before it can be dropped from the pending set.  Each buffer therefore carries
 * its own accumulated range: this frame's dirty is added to both, the buffer
 * being written copies its own accumulation and clears it, and the other keeps
 * owing those lines until its turn.  Getting that wrong leaves stale bands from
 * two frames ago on alternate frames — visible as flicker, not as a stall. */
static UINT32 g_dirty_y0 = 0, g_dirty_y1 = 0;          /* this frame, [y0,y1) */
static UINT32 g_buf_dy0[2], g_buf_dy1[2];              /* per-buffer pending */

static void dirty_union(UINT32 *y0, UINT32 *y1, UINT32 ay0, UINT32 ay1)
{
    if (ay1 <= ay0) return;                            /* empty */
    if (*y1 <= *y0) { *y0 = ay0; *y1 = ay1; return; }  /* was empty */
    if (ay0 < *y0) *y0 = ay0;
    if (ay1 > *y1) *y1 = ay1;
}

/* Mark every line of both buffers dirty — after (re)creating them, and whenever
 * the geometry changes, since their contents are then meaningless. */
static void dirty_mark_all(void)
{
    for (int i = 0; i < 2; i++) { g_buf_dy0[i] = 0; g_buf_dy1[i] = fb.height; }
    g_dirty_y0 = 0; g_dirty_y1 = fb.height;
}

void fb_dirty_mark(UINT32 y, UINT32 h)
{
    if (!h) return;
    if (y >= fb.height) return;
    if (y + h > fb.height) h = fb.height - y;
    dirty_union(&g_dirty_y0, &g_dirty_y1, y, y + h);
}

void fb_clear(UINT32 color)
{
    if (!fb.draw) return;
    for (UINT32 y = 0; y < fb.height; y++) {
        UINT32 *row = fb.draw + (UINTN)y * fb.draw_stride;
        for (UINT32 x = 0; x < fb.width; x++) row[x] = color;
    }
}

static int create_dumb(uint32_t w, uint32_t h, struct dumb *d)
{
    struct drm_mode_create_dumb creq; memset(&creq, 0, sizeof creq);
    creq.width = w; creq.height = h; creq.bpp = 32;
    if (drmIoctl(drm_fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq)) return -1;
    d->handle = creq.handle; d->pitch = creq.pitch; d->size = creq.size;
    if (drmModeAddFB(drm_fd, w, h, 24, 32, creq.pitch, creq.handle, &d->fb_id)) return -1;
    struct drm_mode_map_dumb mreq; memset(&mreq, 0, sizeof mreq);
    mreq.handle = creq.handle;
    if (drmIoctl(drm_fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq)) return -1;
    d->map = mmap(0, creq.size, PROT_READ | PROT_WRITE, MAP_SHARED, drm_fd, mreq.offset);
    if (d->map == MAP_FAILED) { d->map = NULL; return -1; }
    memset(d->map, 0, creq.size);
    return 0;
}

/* §fb-mem-class — 스캔아웃 버퍼로의 쓰기가 «언제» 느려지는지 한 줄로 남긴다.
 *
 * 이 백엔드(CPU postfx, GL 없음)의 비용은 fb_flush 의 backbuf→dumb memcpy 가
 * 지배한다.  실측(make new-qemu, Duke3D 800x600): copy 14,608 us 대 postfx
 * 2,905 us, 풀옵션(Stretch+CRT+AA)에서도 18,023 대 11,520.  그때 대역이
 * 200~216 MB/s 로 찍힌다.
 *
 * 탐침이 그 원인 후보를 둘 죽였다 (2026-08-20, make new-qemu 실측):
 *
 *   pre-modeset   fb 420 us (4,662 MB/s)
 *   scanout-live  fb 457 us (4,376 MB/s)  vs RAM 578 us (3,460 MB/s) = 0.7x
 *
 * ①매핑이 uncached 여서가 아니다 — 4 GB/s 대는 UC 가 낼 수 있는 속도가 아니다.
 * ②스캔아웃 활성화에 딸린 것도 아니다 — modeset 전후가 같고, 심지어 일반 RAM
 *   보다 빠르다.
 * ∴ 200 MB/s 는 **게스트가 도는 동안에만** 나타난다.  같은 줄의 RAM 3,460 MB/s
 * 도 (dev-box 의 같은 코드는 25~40 GB/s) 그 환경의 메모리 자체가 이미 한 자리
 * 느리다는 뜻이라, 남는 설명은 nested QEMU 에서 vCPU 와의 경합이다.  우리 코드의
 * 성질이 아니고, GL 이 붙는 실기에는 애초에 이 복사가 없다 (fb_flush 의 GL 갈래는
 * copy_bytes = 0).
 *
 * 그래서 표본은 scanout-live 하나만 남긴다 — 실제 fb_flush 가 사는 국면이고,
 * 「이 복사가 느리다」는 주장이 다시 나올 때 기준선이 된다.  두 국면 비교가 다시
 * 필요하면 create_dumb 직후에 한 줄 더 부르면 된다.
 *
 * 재는 대상은 back 버퍼다 — 스캔아웃 중인 쪽이 아니고, dirty_mark_all() 이 두
 * 버퍼를 「전량 빚짐」으로 표시하므로 다음 flush 가 전체를 덮는다.  쓰는 값이 0
 * 이라 눈에 보일 일도 없다.
 *
 * ★RAM 쪽 memcpy 에는 배리어가 필요하다.  대상이 그 뒤로 읽히지 않아 컴파일러가
 * 통째로 지운다 — 첫 판이 실제로 그랬고 「RAM 0 us」로 찍혔다.
 * ★출력은 전부 ASCII 다.  이 줄을 읽는 곳 중 하나가 호스트 로그 앱인데 유니코드를
 * 그리지 못해 판정 문구가 물음표로 깨졌다. */
static void probe_fb_memory_class(const struct dumb *d, const char *when)
{
    if (!d || !d->map || !d->size) return;
    size_t n = (size_t)d->size;
    if (n > (2u << 20)) n = (2u << 20);

    void *zero = calloc(1, n);
    void *ram  = malloc(n);
    if (!zero || !ram) { free(zero); free(ram); return; }

    /* 두 대상 모두 타이머 밖에서 한 번 훑어 첫 접근(폴트)을 빼놓는다. */
    memcpy(ram, zero, n);
    __asm__ volatile("" : : "r"(ram) : "memory");

    UINT64 t0 = tsc_rdtsc();
    memcpy(d->map, zero, n);
    __asm__ volatile("" : : "r"(d->map) : "memory");
    UINT64 t1 = tsc_rdtsc();
    memcpy(ram, zero, n);
    __asm__ volatile("" : : "r"(ram) : "memory");
    UINT64 t2 = tsc_rdtsc();

    UINT64 us_fb  = tsc_to_us(t1 - t0);
    UINT64 us_ram = tsc_to_us(t2 - t1);
    UINT64 mb_fb  = us_fb  ? ((UINT64)n * 1000000ull) / (us_fb  * 1048576ull) : 0;
    UINT64 mb_ram = us_ram ? ((UINT64)n * 1000000ull) / (us_ram * 1048576ull) : 0;
    UINT64 ratio10 = (us_fb && us_ram) ? (us_fb * 10ull) / us_ram : 0;

    serial_printf("[drm] scanout write %a: %d KB fb %d us (%d MB/s) vs "
                  "RAM %d us (%d MB/s) = %d.%dx\n",
                  when, (UINT64)(n >> 10), us_fb, mb_fb, us_ram, mb_ram,
                  ratio10 / 10, ratio10 % 10);
    free(zero); free(ram);
}

/* DRM connector type -> short name (the prefix in "HDMI-A-1" / "DP-1" etc.). */
static const char *conn_type_str(uint32_t t)
{
    switch (t) {
    case DRM_MODE_CONNECTOR_VGA:         return "VGA";
    case DRM_MODE_CONNECTOR_DVII:        return "DVI-I";
    case DRM_MODE_CONNECTOR_DVID:        return "DVI-D";
    case DRM_MODE_CONNECTOR_DVIA:        return "DVI-A";
    case DRM_MODE_CONNECTOR_Composite:   return "Composite";
    case DRM_MODE_CONNECTOR_SVIDEO:      return "SVIDEO";
    case DRM_MODE_CONNECTOR_LVDS:        return "LVDS";
    case DRM_MODE_CONNECTOR_Component:   return "Component";
    case DRM_MODE_CONNECTOR_9PinDIN:     return "DIN";
    case DRM_MODE_CONNECTOR_DisplayPort: return "DP";
    case DRM_MODE_CONNECTOR_HDMIA:       return "HDMI-A";
    case DRM_MODE_CONNECTOR_HDMIB:       return "HDMI-B";
    case DRM_MODE_CONNECTOR_TV:          return "TV";
    case DRM_MODE_CONNECTOR_eDP:         return "eDP";
    case DRM_MODE_CONNECTOR_VIRTUAL:     return "Virtual";
    case DRM_MODE_CONNECTOR_DSI:         return "DSI";
    default:                             return "Unknown";
    }
}

/* ASCII case-insensitive equality (avoids a <strings.h> dependency). */
static int ci_eq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
        if (ca != cb) return 0;
    }
    return *a == *b;
}

/* "HDMI-A-1" / "DP-2" — the same spelling /SETUP.INI [monitorN] host uses. */
static void conn_name(const drmModeConnector *c, char *out, size_t n)
{
    snprintf(out, n, "%s-%u", conn_type_str(c->connector_type), c->connector_type_id);
}

/* A connector as a preference candidate: its name + the monitor's EDID identity. */
void host_drm_conn_cand(int fd, const drmModeConnector *c, display_cand_t *d)
{
    memset(d, 0, sizeof *d);
    conn_name(c, d->conn, sizeof d->conn);
    drmModeObjectProperties *pr = drmModeObjectGetProperties(fd, c->connector_id,
                                                             DRM_MODE_OBJECT_CONNECTOR);
    if (!pr) return;
    for (uint32_t i = 0; i < pr->count_props; i++) {
        drmModePropertyRes *p = drmModeGetProperty(fd, pr->props[i]);
        if (!p) continue;
        if (!strcmp(p->name, "EDID") && pr->prop_values[i]) {
            drmModePropertyBlobRes *b = drmModeGetPropertyBlob(fd, (uint32_t)pr->prop_values[i]);
            if (b) {
                display_edid_identity(b->data, b->length, d->id, sizeof d->id, d->name, sizeof d->name);
                drmModeFreePropertyBlob(b);
            }
        }
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(pr);
}
static void conn_cand(const drmModeConnector *c, display_cand_t *d) { host_drm_conn_cand(drm_fd, c, d); }

/* Connected outputs as preference candidates — for Setup's Host Displays ▶
 * Guest Screen list.  0 when no DRM device is open. */
int host_display_outputs(display_cand_t *out, int max)
{
    if (drm_fd < 0 || g_on_firmware_dev) return 0;    /* the firmware's one unnamed output (Unknown-1) is no choice */
    drmModeRes *res = drmModeGetResources(drm_fd);
    if (!res) return 0;
    int n = 0;
    for (int i = 0; i < res->count_connectors && n < max; i++) {
        drmModeConnector *c = drmModeGetConnector(drm_fd, res->connectors[i]);
        if (!c) continue;
        if (c->connection == DRM_MODE_CONNECTED) conn_cand(c, &out[n++]);
        drmModeFreeConnector(c);
    }
    drmModeFreeResources(res);
    return n;
}

/* The output this session settled on, latched at the first acquire on a REAL GPU
 * device and used as an implicit the monitor host pick afterwards.
 *
 * With the monitor host pick unset, pick_output takes the first connected connector in the
 * driver's enumeration order.  That is stable for one device across boots — the
 * order is the driver's registration order and drmModeGetConnector probes rather
 * than reading a cached state — but it says nothing ACROSS devices: simpledrm
 * exposes one connector and amdgpu three, with different ids and a different
 * order, so "first connected" on each is not the same monitor.  Latching the name
 * makes every later pick on a real device reproduce the first one.
 *
 * ★Never latched from, or applied to, the firmware device.  simpledrm names its
 * connector Unknown-1 (DRM_MODE_CONNECTOR_Unknown, simpledrm.c) and exposes no
 * EDID, so the name identifies nothing a GPU driver would recognise — requiring it
 * later would match no connector at all and cost us the display entirely.  That
 * also means the firmware -> GPU jump is not consistent for a MACHINE: only the
 * monitor host pick fixes that one, so we say so when it happens.  (The Manager
 * follows the firmware's monitor by its EDID — firmware_edid_spec below.) */
static char g_conn_name[32];
const char *host_drm_output_name(void) { return g_conn_name; }   /* §host-mon — host/host_edid.c */

/* Choose the CRTC that will drive this connector.
 *
 * A CRTC is a scanout engine and there are only a few (four on the Raven Ridge
 * board this was written against, for three connectors), so which one we take is
 * not free: drmModeSetCrtc reassigns it to the single connector we pass, and
 * anything else it was driving goes dark.  This used to be
 *
 *     if (!crtc && res->count_crtcs > 0) crtc = res->crtcs[0];
 *
 * which grabs CRTC 0 whatever it happens to be doing, and fires exactly when the
 * connector is not currently driven — i.e. the normal case when WE are the first
 * to light it.  Two ways for that to go wrong: crtcs[0] may not be wired to this
 * connector at all (the modeset just fails), or it may be driving someone else's
 * monitor, which then goes dark with nothing in the log to say why.
 *
 * So: keep the CRTC already driving us if there is one (disturbs nothing), else
 * take an idle CRTC this connector can actually use, and only as a last resort
 * displace a busy one — loudly, because that turns off a monitor.
 *
 * possible_crtcs is a bitmask of INDICES into res->crtcs, not of CRTC ids. */
static uint32_t pick_crtc_for(drmModeRes *res, drmModeConnector *c)
{
    if (c->encoder_id) {                              /* already ours — keep it */
        drmModeEncoder *e = drmModeGetEncoder(drm_fd, c->encoder_id);
        if (e) {
            uint32_t cur = e->crtc_id;
            drmModeFreeEncoder(e);
            if (cur) return cur;
        }
    }

    uint32_t legal = 0;                               /* union over this connector's encoders */
    for (int i = 0; i < c->count_encoders; i++) {
        drmModeEncoder *e = drmModeGetEncoder(drm_fd, c->encoders[i]);
        if (!e) continue;
        legal |= e->possible_crtcs;
        drmModeFreeEncoder(e);
    }

    for (int i = 0; i < res->count_crtcs; i++) {      /* prefer one scanning nothing out */
        if (!(legal & (1u << i))) continue;
        drmModeCrtc *cr = drmModeGetCrtc(drm_fd, res->crtcs[i]);
        if (!cr) continue;
        int idle = !cr->mode_valid;
        drmModeFreeCrtc(cr);
        if (idle) return res->crtcs[i];
    }

    for (int i = 0; i < res->count_crtcs; i++) {      /* last resort: displace someone */
        if (!(legal & (1u << i))) continue;
        serial_printf("[drm] no idle CRTC for connector %u -- taking crtc %u, which is "
                      "driving another output; that monitor goes dark\n",
                      (UINT64)c->connector_id, (UINT64)res->crtcs[i]);
        return res->crtcs[i];
    }

    serial_printf("[drm] connector %u has no CRTC that can drive it (possible_crtcs=0x%x)\n",
                  (UINT64)c->connector_id, (UINT64)legal);
    return 0;
}

/* Pick the output connector.  If /SETUP.INI [monitor1] host names a
 * connector ("HDMI-A-1" / "DP-1") and it's connected, use it; otherwise fall back
 * to the first connected connector with a mode + a usable CRTC.  This is the
 * display contract, and BOTH phases go through it — the firmware's device and the
 * GPU's alike — so the app never appears on a monitor it was not given.
 *
 * The connector choice IS the contract; the CRTC choice below is a separate
 * question (which engine drives it) and never changes which monitor we appear on.
 *
 * strict_want: fail instead of falling back when the monitor host pick names a connector
 * this device does not have.  Used for the firmware device, which typically
 * exposes only the one output the firmware happened to light.  Falling back there
 * would mean "the contracted monitor is not reachable yet, so draw on some other
 * one" — precisely the contract violation.  Better to draw nothing and let the
 * kernel console keep the screen until the GPU's device can honour the contract. */
/* The connector the guest is contracted to: GUEST_DISPLAY=<name> (a dev-box run's
 * env — the run image's /SETUP.INI is not something a make line can set) before
 * /SETUP.INI [monitor1] host.  NULL = unpinned. */
BOOLEAN host_vol_ours(void) { return TRUE; }      /* config/host_cfg.h §host-vol: no desktop here turns the sound down */

static BOOLEAN manager_run(void)
{
    const char *m = getenv("OSA_MANAGER");
    if (m && atoi(m) > 0) return TRUE;
    /* §screen-keep: a machine's Settings opened from the Manager (Setup with no VM) shows no
     * guest either — it stays on the Manager's monitor. */
    return getenv("OSA_SETUP_ONLY") && getenv("OSA_SETUP_NOVM");
}

/* §mgr-fw-monitor (2026-11-24 user): the firmware's screen — the size of the framebuffer the
 * firmware (and GRUB after it) drew on, as the kernel got it at boot (boot_params.screen_info:
 * orig_video_isVGA 0x0F · lfb_width 0x12 · lfb_height 0x14 — still there after the GPU driver
 * took the screen over).  0 = not known (not EFI/VESA, or no /sys/kernel/boot_params). */
static void firmware_screen_size(UINT32 *w, UINT32 *h)
{
    *w = *h = 0;
    FILE *f = fopen("/sys/kernel/boot_params/data", "rb");
    if (!f) return;
    unsigned char b[0x16];
    size_t n = fread(b, 1, sizeof b, f);
    fclose(f);
    if (n < sizeof b) return;
    const unsigned char kind = b[0x0f];          /* 0x70 EFI · 0x23 VESA */
    if (kind != 0x70 && kind != 0x23) return;
    *w = (UINT32)(b[0x12] | b[0x13] << 8);
    *h = (UINT32)(b[0x14] | b[0x15] << 8);
}

/* §screen-keep (2026-12-25 user): the monitor in use goes on being used across the image swap
 * (host/reset.c reexec_app) — back from a machine, the Manager is on the monitor that machine
 * was on, not on one it works out again.  A monitor that is gone: the rules below. */
static char g_conn_spec[96];                 /* display_pref spec of the main output (GPU device only) */
static char g_conn_name[32];                 /* this session's output — the long comment above pick_crtc_for */
static char g_conn_here[32];                 /* the output in use now: another one while its monitor is away (§mon-follow) */
void host_display_carry(void)
{
    if (g_conn_spec[0]) setenv("OSA_SCREEN", g_conn_spec, 1);
    /* §mon-follow: a guest reboot while the picture is on another monitor — the next image still goes back to this one */
    if (g_conn_name[0] && g_conn_here[0] && !ci_eq(g_conn_name, g_conn_here)) setenv("OSA_SCREEN_HOME", g_conn_name, 1);
    else unsetenv("OSA_SCREEN_HOME");
}

/* The monitor the firmware lit, by its EDID — "edid:<id>", or "" when the firmware gave none.
 * boot_params.edid_info (0x140), filled by our kernel's EFI stub
 * (appliance/kernel/patches/0002-efistub-gop-edid.patch). */
static const char *firmware_edid_spec(void)
{
    static char spec[48];
    static int read_once;
    if (read_once) return spec;
    read_once = 1;
    FILE *f = fopen("/sys/kernel/boot_params/data", "rb");
    if (!f) return spec;
    unsigned char b[0x140 + 128];
    size_t n = fread(b, 1, sizeof b, f);
    fclose(f);
    char id[40] = "", name[16] = "";
    if (n == sizeof b) display_edid_identity(b + 0x140, 128, id, sizeof id, name, sizeof name);
    if (id[0]) snprintf(spec, sizeof spec, "edid:%s", id);
    serial_printf("[drm] firmware monitor: %a (%a)\n", id[0] ? id : "no EDID from the firmware", name[0] ? name : "-");
    return spec;
}

static const char *display_want(const char **why)
{
    const char *e = getenv("GUEST_DISPLAY");
    if (e && *e) { if (why) *why = "GUEST_DISPLAY"; return e; }
    /* The Manager has no guest monitor: This Computer Only's Monitor-1 pick is where a
     * MACHINE's guest screen goes, not where the Manager goes (user 11-24).  The Manager
     * keeps the monitor in use (§screen-keep), and with none yet follows the firmware's
     * (its EDID here, else the screen size — pick_output §mgr-fw-monitor). */
    if (manager_run()) {
        const char *k = getenv("OSA_SCREEN");
        if (k && *k) { if (why) *why = "monitor in use"; return k; }
        k = firmware_edid_spec();
        if (*k) { if (why) *why = "firmware monitor"; return k; }
        return NULL;
    }
    const setup_cfg_t *cfg = setup_cfg_get();
    /* The guest monitor the video card is cabled to (Devices ▶ Display) — its host
     * pick.  "none" (that guest monitor is on no host monitor) falls back to
     * (auto): the shown monitor is always visible (DESIGN-SETUP-LAYOUT.md §3.5).
     * The machine's (auto) is this computer's pick when it has one (host_cfg.h —
     * also the Manager's own monitor, which runs without a machine). */
    /* The main output is card 0's monitor's — not the shown one's: with one host
     * output the Switch Guest Monitor hotkey changes what this output shows, not
     * which output it is (§dual-head; card 1's own output is drm_spare.c's). */
    const UINT32 m0 = cfg ? CARD_MON_IDX(*cfg, 0) : 0;
    const char *mh = cfg ? cfg->mon[m0].host : "";
    const char *h = host_cfg_mon_spec(mh, (int)m0);
    if (h[0] && strcmp(h, "none") != 0) {
        if (why) *why = mh[0] ? "monitor host" : "this computer's monitor";
        return h;
    }
    return NULL;
}

static int pick_output(BOOLEAN strict_want, BOOLEAN is_firmware_dev)
{
    const char *why  = NULL;
    const char *want = display_want(&why);
    if (is_firmware_dev && manager_run()) want = NULL;   /* its one output IS the firmware's monitor */
    BOOLEAN pinned = want != NULL;
    const char *k0 = want;
    if (!is_firmware_dev && !g_conn_name[0]) {
        const char *h = getenv("OSA_SCREEN_HOME");      /* §mon-follow (host_display_carry) */
        if (h && *h) snprintf(g_conn_name, sizeof g_conn_name, "%s", h);
    }

    /* No configured output: hold whatever this session already settled on, so a
     * later device change reproduces the first choice instead of re-running
     * "first connected" against a different connector list.  Not on the firmware
     * device — its Unknown-1 means nothing to a GPU driver. */
    if (!want && !is_firmware_dev && g_conn_name[0]) { want = g_conn_name; why = "session latch"; }

    drmModeRes *res = drmModeGetResources(drm_fd);
    if (!res) return -1;
    int ok = -1;
    char chosen[32] = "";

    /* The usable outputs (connected, with a mode), as preference candidates. */
    enum { MAXC = 16 };
    display_cand_t cand[MAXC];
    uint32_t       cid[MAXC];
    UINT32         pw[MAXC], ph[MAXC];       /* preferred (native) mode — §mgr-fw-monitor */
    BOOLEAN        has_fw[MAXC];             /* the firmware screen's size is one of its modes */
    UINT32         fw_w = 0, fw_h = 0;
    if (manager_run() && !is_firmware_dev) firmware_screen_size(&fw_w, &fw_h);
    int nc = 0;
    for (int i = 0; i < res->count_connectors && nc < MAXC; i++) {
        drmModeConnector *c = drmModeGetConnector(drm_fd, res->connectors[i]);
        if (!c) continue;
        if (c->connection == DRM_MODE_CONNECTED && c->count_modes > 0) {
            conn_cand(c, &cand[nc]);
            int pm = 0;                                   /* the PREFERRED mode, else the first */
            for (int m = 0; m < c->count_modes; m++)
                if (c->modes[m].type & DRM_MODE_TYPE_PREFERRED) { pm = m; break; }
            pw[nc] = c->modes[pm].hdisplay; ph[nc] = c->modes[pm].vdisplay;
            has_fw[nc] = FALSE;
            for (int m = 0; m < c->count_modes; m++)
                if (fw_w && c->modes[m].hdisplay == fw_w && c->modes[m].vdisplay == fw_h) has_fw[nc] = TRUE;
            cid[nc++] = c->connector_id;
        }
        drmModeFreeConnector(c);
    }

    /* pass 0: the preference (monitor by EDID, then connector — display_pref.h);
     * pass 1: the first usable output.  strict_want stops after pass 0 — no silent
     * substitution of a monitor on the firmware device. */
    int want_idx = want ? display_pref_pick(want, cand, nc) : -1;

    /* §mgr-fw-monitor: the Manager goes where the firmware and GRUB just were — the one
     * connected output whose native size is the firmware screen's.  Seen on real hardware
     * (11-24): firmware + GRUB on HDMI (1920x1080), the Manager then on DVI (1600x900)
     * because DVI comes first in amdgpu's connector list.  Not unique (same-size monitors,
     * or a firmware mode that is no monitor's native one) → the usual first-connected. */
    if (want_idx < 0 && manager_run() && !is_firmware_dev) {
        if (want) serial_printf("[drm] manager: %a '%a' is not on this card\n", why, want);
        want = NULL;
        const UINT32 fw = fw_w, fh = fw_h;
        for (int k = 0; k < nc; k++)
            serial_printf("[drm] manager: output %a native %ux%u%a\n", cand[k].conn, (UINT64)pw[k], (UINT64)ph[k],
                          has_fw[k] ? " (has the firmware size)" : "");
        /* 1) the one output whose NATIVE size it is; 2) else the one output that has that
         * size among its modes — the kernel's video=efifb:auto puts the firmware screen on
         * its largest GOP mode, and a real GPU's GOP lists the lit monitor's EDID modes
         * (QEMU's OVMF lists its own, 2048x2048: neither rule matches, first connected). */
        int hit = -1, hits = 0;
        const char *how = "native";
        for (int k = 0; k < nc; k++)
            if (fw && pw[k] == fw && ph[k] == fh) { hit = k; hits++; }
        if (hits != 1) {
            hit = -1; hits = 0; how = "a mode";
            for (int k = 0; k < nc; k++) if (has_fw[k]) { hit = k; hits++; }
        }
        serial_printf("[drm] manager: firmware screen %ux%u -> %a%a%a\n", (UINT64)fw, (UINT64)fh,
                      hits == 1 ? cand[hit].conn : hits ? "several outputs have that size (first connected)"
                                                        : "no output has that size (first connected)",
                      hits == 1 ? " by " : "", hits == 1 ? how : "");
        if (hits == 1) { want = cand[hit].conn; why = "firmware screen"; want_idx = hit; }
        pinned = TRUE;                               /* the Manager has no monitor setting to point at */
    }
    /* No monitor of its own here: not the one guest Monitor-2 asks for, if there is a choice (the Manager has no Monitor-2). */
    const int any = manager_run() ? 0 : display_pref_fallback(host_cfg_head2_spec(), cand, nc);
    int last_pass = (want && strict_want) ? 0 : 1;
    for (int pass = (want ? 0 : 1); pass <= last_pass && ok < 0; pass++) {
        for (int i = -1; i < nc && ok < 0; i++) {
            const int k = i < 0 ? any : i;                /* `any` first, then the rest in order */
            if (k < 0 || k >= nc || (pass == 0 && k != want_idx)) continue;
            drmModeConnector *c = drmModeGetConnector(drm_fd, cid[k]);
            if (!c) continue;
            g_conn_id = c->connector_id;
            g_mode    = c->modes[0];                  /* preferred mode */
            g_crtc_id = pick_crtc_for(res, c);
            if (g_crtc_id) {
                ok = 0;
                snprintf(chosen, sizeof chosen, "%s", cand[k].conn);
                snprintf(g_conn_here, sizeof g_conn_here, "%s", cand[k].conn);
                if (k0 && k0 == getenv("OSA_SCREEN") && pass)      /* the Manager's own monitor is away: still its own (§mon-follow) */
                    snprintf(g_conn_spec, sizeof g_conn_spec, "%s", k0);
                else if (!is_firmware_dev)     /* connector first: two monitors of one model can share an EDID identity */
                    snprintf(g_conn_spec, sizeof g_conn_spec, "conn:%s%s%s", cand[k].conn,
                             cand[k].id[0] ? ",edid:" : "", cand[k].id);
                if (cand[k].id[0])
                    serial_printf("[drm] monitor on %a: %a (%a)\n", cand[k].conn, cand[k].id,
                                  cand[k].name[0] ? cand[k].name : "-");
            }
            drmModeFreeConnector(c);
        }
    }
    drmModeFreeResources(res);
    if (want)
        serial_printf("[drm] %a='%a' -> connector %u (%a, ok=%d)\n",
                      why, want, (UINT64)g_conn_id, chosen[0] ? chosen : "-", (INT64)ok);

    if (ok == 0 && !is_firmware_dev && chosen[0]) {
        if (!g_conn_name[0]) {
            /* First real device.  If we got here off the firmware device, the
             * monitor may well have changed — nothing could have carried the
             * firmware's choice across, so name what we landed on and how to pin
             * it, rather than letting a silent jump look like a glitch. */
            snprintf(g_conn_name, sizeof g_conn_name, "%s", chosen);
            serial_printf("[drm] output for this session: %a%a\n", g_conn_name,
                          pinned
                              ? "" : "  (unpinned -- pick it in OS Adapter Manager > This "
                                     "Computer, a machine's Host Displays, or GUEST_DISPLAY=<name> on a dev-box run)");
        } else if (!ci_eq(g_conn_name, chosen)) {
            serial_printf("[drm] %a is not connected -- on %a until it is\n", g_conn_name, chosen);
        }
    }
    return ok;
}

/* Phase 1: the firmware framebuffer (SimpleDRM /dev/fb0).  Immediate — no GPU
 * driver wait — so the POST screen shows the instant the VMM starts. */
/* One-shot dump of the whole DRM display topology to the in-memory serial log
 * (exportable via Host Log) — every /dev/dri card's connectors (name, status,
 * preferred mode, physical mm size) and CRTCs (active mode + scanned fb), plus the
 * firmware efifb dims.  For diagnosing dual-monitor layout on real HW: which
 * connector the firmware/GRUB left (the simpledrm card), what amdgpu brought up,
 * and which we drive.  serial_printf reads every numeric arg 64-bit and has no
 * length modifiers, so all ints are cast to UINT64. */
static void drm_dump_topology(const char *when)
{
    serial_printf("[drm-topo] ==== %s (owned fb=%ux%u g_disp=%u) ====\n",
                  when, (UINT64)fb.width, (UINT64)fb.height, (UINT64)g_disp);
    for (int i = 0; i < 8; i++) {
        char path[32];
        snprintf(path, sizeof path, "/dev/dri/card%d", i);
        int fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        drmVersion *v = drmGetVersion(fd);
        drmModeRes *r = drmModeGetResources(fd);
        serial_printf("[drm-topo] card%u driver=%s conns=%u crtcs=%u\n",
                      (UINT64)i, (v && v->name) ? v->name : "?",
                      (UINT64)(r ? r->count_connectors : 0),
                      (UINT64)(r ? r->count_crtcs : 0));
        if (r) {
            for (int c = 0; c < r->count_connectors; c++) {
                drmModeConnector *con = drmModeGetConnector(fd, r->connectors[c]);
                if (!con) continue;
                const char *st = con->connection == DRM_MODE_CONNECTED ? "conn"
                               : con->connection == DRM_MODE_DISCONNECTED ? "disc" : "unk";
                UINT64 pw = 0, ph = 0, pr = 0;
                if (con->count_modes > 0) {
                    pw = con->modes[0].hdisplay; ph = con->modes[0].vdisplay;
                    pr = con->modes[0].vrefresh;
                }
                /* DPMS, and the CRTC this connector's encoder currently feeds.
                 *
                 * Without these the dump cannot tell a black PICTURE from a dead
                 * OUTPUT.  Hardware showed crtc 77 still `on 1920x1080 fb=109`
                 * through our takeover while that monitor showed nothing at all —
                 * so the scanout configuration is intact and the question moved to
                 * whether the connector is still being driven.  DPMS off means the
                 * output was powered down; DPMS on with an intact CRTC means the
                 * framebuffer's CONTENT went black under us. */
                UINT64 dpms = (UINT64)-1;
                drmModeObjectProperties *props =
                    drmModeObjectGetProperties(fd, con->connector_id, DRM_MODE_OBJECT_CONNECTOR);
                if (props) {
                    for (uint32_t pi = 0; pi < props->count_props; pi++) {
                        drmModePropertyRes *pr2 = drmModeGetProperty(fd, props->props[pi]);
                        if (!pr2) continue;
                        if (strcmp(pr2->name, "DPMS") == 0) dpms = props->prop_values[pi];
                        drmModeFreeProperty(pr2);
                        if (dpms != (UINT64)-1) break;
                    }
                    drmModeFreeObjectProperties(props);
                }
                UINT64 enc_crtc = 0;
                if (con->encoder_id) {
                    drmModeEncoder *e2 = drmModeGetEncoder(fd, con->encoder_id);
                    if (e2) { enc_crtc = e2->crtc_id; drmModeFreeEncoder(e2); }
                }
                serial_printf("[drm-topo]   conn id=%u %s-%u %s modes=%u mm=%ux%u enc=%u->crtc%u "
                              "dpms=%d pref=%ux%u@%u\n",
                              (UINT64)con->connector_id, conn_type_str(con->connector_type),
                              (UINT64)con->connector_type_id, st, (UINT64)con->count_modes,
                              (UINT64)con->mmWidth, (UINT64)con->mmHeight,
                              (UINT64)con->encoder_id, enc_crtc, (INT64)dpms, pw, ph, pr);
                drmModeFreeConnector(con);
            }
            for (int c = 0; c < r->count_crtcs; c++) {
                drmModeCrtc *crtc = drmModeGetCrtc(fd, r->crtcs[c]);
                if (!crtc) continue;
                serial_printf("[drm-topo]   crtc id=%u %s %ux%u fb=%u\n",
                              (UINT64)crtc->crtc_id, crtc->mode_valid ? "on" : "off",
                              (UINT64)crtc->width, (UINT64)crtc->height,
                              (UINT64)crtc->buffer_id);
                drmModeFreeCrtc(crtc);
            }
            drmModeFreeResources(r);
        }
        if (v) drmFreeVersion(v);
        close(fd);
    }
    serial_printf("[drm-topo] ============================================\n");
}

/* Pull the kernel ring buffer (/dev/kmsg) into the in-memory log: the display
 * detection (firmware fb, simpledrm, amdgpu connectors/modes, EDID, console
 * handoff) happens in the KERNEL before the VMM runs, so it never reaches our
 * serial ring — but /dev/kmsg lets the VMM read it back and re-log the relevant
 * lines so they're captured by the (exportable) Host Log. */
static void drm_dump_kmsg(void)
{
    int fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) { serial_printf("[drm-kmsg] (no /dev/kmsg)\n"); return; }
    /* Print OUR clock beside the kernel's: every k= below is the kernel's own
     * reading, this t= is ours, and they are the same clock read two ways.  If
     * the last k= and this t= disagree, the reading is broken; if they agree,
     * the time really elapsed and the question becomes where. */
    /* ★필터를 끄는 스위치(DBG_CLASSES=KMSG).  평소에는 drm/fb 키워드만 남기는데, 그러면 «매칭되는
     * 줄이 없는 구간» 이 로그에서 그냥 공백으로 보인다 — 실제로 2026-08-20 실기
     * 로그에서 k=281~2048 ms 의 1.77 s 가 그렇게 비어 있었고, 커널이 무엇을 하느라
     * PID 1 을 그때야 띄웠는지 «원리적으로» 알 수 없었다.  첫 픽셀이 늦는 이유를
     * 재려면 그 구간이 필요하다.  KMSG 클래스가 켜져 있으면 전부 찍고 상한도 올린다
     * (acquire 에 ~500 ms 를 얹으니 진단용).
     * ★필터된 덤프 자체는 클래스와 무관하게 항상 찍는다 — 첫 화면 «전» 의 일은 나중에
     *   켜서 다시 볼 수 없고, 실기에는 serial 이 없어 Host Log 가 유일한 회수 경로다. */
    int all = debug_class_is_on(DBG_CLS_KMSG);
    int cap = all ? 4000 : 250;
    serial_printf("[drm-kmsg] ==== kernel %a log (our t=%d ms) ====\n",
                  all ? "FULL" : "drm/fb", (UINT64)host_uptime_ms());
    char buf[8192];
    int n_logged = 0, n_read = 0;
    for (;;) {
        ssize_t n = read(fd, buf, sizeof buf - 1);
        if (n <= 0) break;                       /* EAGAIN once caught up */
        if (++n_read > 4000) break;              /* ring-walk cap */
        buf[n] = 0;
        /* Record = "prio,seq,ts_usec,flags;text".  KEEP ts_usec: it is the
         * KERNEL's own reading of the same clock our uptime_ms() stamps use, and
         * the only value that can cross-check them.  We dropped it here before,
         * which left a t= of 190 s on a boot that visibly took seconds with no
         * way to tell "the clock is wrong" from "the time really passed". */
        char *msg = strchr(buf, ';');
        long ts_ms = -1;
        if (msg) {
            *msg = 0;                            /* terminate the header for parsing */
            char *c1 = strchr(buf, ',');
            char *c2 = c1 ? strchr(c1 + 1, ',') : NULL;
            if (c2) {
                long us = 0;
                for (char *p = c2 + 1; *p >= '0' && *p <= '9'; p++)
                    us = us * 10 + (*p - '0');
                ts_ms = us / 1000;
            }
            msg++;
        } else {
            msg = buf;
        }
        char *nl = strchr(msg, '\n'); if (nl) *nl = 0;
        if (all ||
            strstr(msg, "drm")    || strstr(msg, "amdgpu") || strstr(msg, "efifb")  ||
            strstr(msg, "simple") || strstr(msg, "fb0")    || strstr(msg, "i915")   ||
            strstr(msg, "nouveau")|| strstr(msg, "EDID")   || strstr(msg, "Console")||
            strstr(msg, "HDMI")   || strstr(msg, "DP-")    || strstr(msg, "eDP")    ||
            strstr(msg, "radeon") || strstr(msg, "bochs")  ||   /* now loadable too */
            strstr(msg, "osa-init")) {       /* appliance-init's boot-timing stamps */
            serial_printf("[drm-kmsg] k=%d ms | %a\n", (INT64)ts_ms, msg);
            if (++n_logged > cap) break;
        }
    }
    serial_printf("[drm-kmsg] ==== (%d lines) ====\n", (UINT64)n_logged);
    close(fd);
}

static void drain_flip(void);   /* defined with fb_flush below */

/* Promote the renderer to GBM/EGL on the device we ALREADY own, without ever
 * letting go of it.
 *
 * ★The device stays master and keeps scanning out the dumb buffer for the whole
 * of drm_gl_init().  That matters more than it looks: on real hardware
 * drm_gl_init is where Mesa's dlopen half comes off META and it measured 5.41 s
 * (t=4760 -> 10170 ms).  The first cut released the device first and only then
 * initialised GL, so fbcon took the console back and held the screen for those
 * 5.4 seconds — the POST flashed up once at acquire and vanished again.  Prepare
 * the new renderer fully, THEN switch: the same rule as paint-before-modeset,
 * which this code had already established and then broke.
 *
 * Returns 0 with the GL scanout live, -1 leaving the dumb-buffer path untouched
 * and still on screen. */
static int drm_promote_gl_in_place(void)
{
    uint32_t w = fb.width, h = fb.height;

    if (drm_gl_init(drm_fd, w, h) != 0) return -1;

    glViewport(0, 0, (int)w, (int)h);
    present_paint_no_flush();                    /* fill the EGL surface first */
    uint32_t first = drm_gl_swap_lock();
    if (!first ||
        drmModeSetCrtc(drm_fd, g_crtc_id, first, 0, 0, &g_conn_id, 1, &g_mode)) {
        serial_printf("[drm] GBM modeset failed (%a) -- staying on dumb buffers\n",
                      first ? strerror(errno) : "no scanout buffer");
        drm_gl_shutdown();
        return -1;
    }
    drm_gl_retire();
    drm_gl_unbind();

    /* The dumb buffers are off-screen now; fb_flush takes the GL branch. */
    drain_flip();
    for (int i = 0; i < 2; i++) {
        if (g_buf[i].map)   { munmap(g_buf[i].map, g_buf[i].size); g_buf[i].map = NULL; }
        if (g_buf[i].fb_id) { drmModeRmFB(drm_fd, g_buf[i].fb_id); g_buf[i].fb_id = 0; }
        if (g_buf[i].handle) {
            struct drm_mode_destroy_dumb d; memset(&d, 0, sizeof d);
            d.handle = g_buf[i].handle;
            drmIoctl(drm_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &d);
            g_buf[i].handle = 0;
        }
    }
    return 0;
}

/* Release the DRM device we currently own, keeping fb.backbuf (the composition
 * target is device-independent — see the reuse note in drm_bringup).  Needed for
 * the firmware-device -> GPU-device handoff: two DRM masters cannot own the same
 * outputs, so the first one has to let go before the second modesets. */
static void drm_release_device(void)
{
    if (drm_fd < 0) return;

    /* 조건 없이.  drm_gl_active() 는 «화면이 GL 로 넘어갔나» 이지 «자원이
     * 있나» 가 아니다 — 비동기 준비만 끝난 상태가 정확히 그 사이에 있고,
     * 그걸 안 헐면 죽은 fd 위의 GBM/EGL 이 남는다.  teardown 은 아무것도
     * 없을 때 불러도 안전하다. */
    drm_gl_shutdown();

    for (int i = 0; i < 2; i++) {
        if (g_buf[i].map)  { munmap(g_buf[i].map, g_buf[i].size); g_buf[i].map = NULL; }
        if (g_buf[i].fb_id) { drmModeRmFB(drm_fd, g_buf[i].fb_id); g_buf[i].fb_id = 0; }
        if (g_buf[i].handle) {
            struct drm_mode_destroy_dumb d; memset(&d, 0, sizeof d);
            d.handle = g_buf[i].handle;
            drmIoctl(drm_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &d);
            g_buf[i].handle = 0;
        }
    }
    /* Nothing to put back.  Dropping master hands the device to the kernel's own
     * fbdev client, which re-modesets every output itself — that is what makes the
     * console reappear when the VMM exits.  Restoring the previous CRTC first
     * would only flash it onto a screen about to be re-modeset anyway. */
    drmDropMaster(drm_fd);
    close(drm_fd);
    drm_fd = -1;
    g_front = 0;
    g_flip_pending = 0;
}

static int gpu_device_ready(void);      /* defined with the promote logic below */

/* §multi-gpu (2026-12-16 · real hardware) — what can this card show?
 *   0 = no connected output with a mode · 1 = it has one · 2 = the wanted monitor is on it.
 * A computer with a graphics card and a CPU-integrated GPU has two KMS cards, and
 * the numbering does not say which one the monitor is cabled to: the first boot
 * worked because only card1 had probed, and the guest's first reboot (re-exec, both
 * up) took card0, found no monitor on it and retried card0 for ever on a black screen.
 * The kernel's last known state first (no EDID read); a real probe only when that
 * shows nothing and `probe` allows it. */
static int card_rank(int fd, const char *want, BOOLEAN probe)
{
    enum { MAXC = 16 };
    drmModeRes *r = drmModeGetResources(fd);
    if (!r) return 0;
    int rank = 0;
    for (int pass = 0; pass < (probe ? 2 : 1) && rank == 0; pass++) {
        display_cand_t cand[MAXC];
        int nc = 0;
        for (int i = 0; i < r->count_connectors && nc < MAXC; i++) {
            drmModeConnector *c = pass ? drmModeGetConnector(fd, r->connectors[i])
                                       : drmModeGetConnectorCurrent(fd, r->connectors[i]);
            if (!c) continue;
            if (c->connection == DRM_MODE_CONNECTED && c->count_modes > 0)
                host_drm_conn_cand(fd, c, &cand[nc++]);
            drmModeFreeConnector(c);
        }
        if (nc) rank = (want && display_pref_pick(want, cand, nc) >= 0) ? 2 : 1;
    }
    drmModeFreeResources(r);
    return rank;
}

/* Is the firmware device all we are ever going to get?
 *
 * TRUE once every GPU driver has been probed (PID 1 creates the GPU_PENDING
 * marker when its modprobes return) and none of them bound anything — an Arc or a
 * server BMC or an NVIDIA card nouveau could not drive.  Then simpledrm is not a
 * phase we are passing through, it is the display for this session. */
static BOOLEAN firmware_device_is_final(void)
{
    const char *marker = getenv("GPU_PENDING");
    if (marker && *marker && access(marker, F_OK) != 0) return FALSE;   /* still probing */
    return !gpu_device_ready();
}

/* Acquire a DRM-KMS output: scan for a device, pick_output() it, take master,
 * modeset.  Returns 0 with fb.* pointing at a composition buffer for that output,
 * -1 if no acceptable device is ready yet (the caller retries on a later tick).
 *
 * accept_firmware: also accept the firmware's simpledrm device.  TRUE before the
 * real GPU driver has appeared, so the screen is ours from the first tick instead
 * of belonging to fbcon until the GPU probes.  vkms is never taken.
 *
 * want_gl: try the GBM/EGL scanout.  ★FALSE on the first acquire, and that is the
 * whole point of the two phases.  Getting a picture up needs a CRTC and a dumb
 * buffer — nothing more — whereas GL needs Mesa's dlopen half (~217 MB of
 * gallium + LLVM off META).  Folding GL into the first acquire put all of that on
 * the path to the first pixel and collapsed the CPU-drawing window to nothing:
 * on a machine whose GPU driver is already up before the VMM starts, "acquire"
 * and "promote" became the same instant.  So acquire with CPU postfx, and let
 * host_display_promote() upgrade the RENDERER afterwards.
 *
 * ★The promote phase carries TWO axes and they are independent.  The RENDERER
 * axis (CPU postfx -> GL) is now the normal case since GL defaults on, but even
 * when GL is off the DEVICE axis (firmware simpledrm -> GPU device) still runs,
 * and that one is NOT optional: simpledrm dies when the GPU driver probes.
 * Do not fold the promote phase away on the grounds that GL is off.
 *
 * The display policy is NOT set here — setup_cfg_init already pushed the user's
 * /SETUP.INI scale/CRT to postfx. */
static int drm_bringup(BOOLEAN accept_firmware, BOOLEAN want_gl)
{
    /* Declared up here because the paint-before-modeset ordering publishes the
     * new draw target early, and every `goto fail` past that point must be able
     * to roll it back. */
    UINT32  old_w = 0, old_h = 0;
    UINT32 *old_backbuf = NULL, *newbuf = NULL;
    int     fb_published = 0;
    int     took_firmware = 0;

    const char *want = getenv("DRM_DEVICE");
    if (want && *want) {
        int fd = open(want, O_RDWR | O_CLOEXEC);
        if (fd >= 0) {
            drmModeRes *r = drmModeGetResources(fd);
            if (r && r->count_connectors > 0) { drm_fd = fd; drmModeFreeResources(r); }
            else { if (r) drmModeFreeResources(r); close(fd); }
        }
        if (drm_fd < 0) return -1;
    }
    /* §multi-gpu: look at every card, keep the one whose outputs rank best (the
     * first of equals — with one card, or no monitor anywhere, the old order). */
    int best = -1;
    const char *mon = display_want(NULL);
    if (!mon && g_conn_name[0]) mon = g_conn_name;         /* pick_output's session latch */
    for (int i = 0; i < 8; i++) {
        if (want && *want) break;                          /* DRM_DEVICE named the card */
        char path[32];
        snprintf(path, sizeof path, "/dev/dri/card%d", i);
        int fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        drmModeRes *r = drmModeGetResources(fd);          /* has KMS? */
        int n_conns  = r ? r->count_connectors : 0;
        int has_kms  = n_conns > 0;
        if (r) drmModeFreeResources(r);
        if (!has_kms) { close(fd); continue; }
        /* vkms is a virtual test card with no physical output — never ours.
         * simpledrm IS the firmware's device: acceptable while that is all there
         * is (phase 1), rejected once we are hunting for the accelerated GPU. */
        drmVersion *v = drmGetVersion(fd);
        int is_fw   = v && v->name && strcmp(v->name, "simpledrm") == 0;
        int is_vkms = v && v->name && strcmp(v->name, "vkms") == 0;
        int skip    = is_vkms || (is_fw && !accept_firmware);
        /* Timestamped, because this line doubles as the record of HOW OFTEN we
         * look.  The scan runs once per present tick, and during POST those are
         * sparse, so the wait between a driver becoming usable and our noticing
         * is bounded by the tick interval — which is a cost of ours, distinct
         * from the driver's own initialisation, and the two are worth telling
         * apart when accounting for the black window.  With t= here that reading
         * comes straight off the log instead of being inferred. */
        static int scan_logged;
        if (!scan_logged)
            serial_printf("[drm-scan] t=%d ms /dev/dri/card%d: driver=%s kms=%d skip=%d\n",
                          (UINT64)host_uptime_ms(), (INT64)i, (v && v->name) ? v->name : "?",
                          (INT64)has_kms, (INT64)skip);
        /* the firmware device ranks below any GPU card that has a monitor */
        int rank = skip ? -1 : is_fw ? 0 : card_rank(fd, mon, TRUE);
        if (!skip && rank > best) {
            if (drm_fd >= 0) close(drm_fd);
            drm_fd = fd; best = rank;
            if (v && v->name) snprintf(g_drv_name, sizeof g_drv_name, "%s", v->name);   /* for the online log */
            g_drv_conns = n_conns;
            took_firmware = is_fw;
        } else close(fd);
        if (v) drmFreeVersion(v);
    }
    if (drm_fd < 0) return -1;                             /* nothing acceptable yet */
    host_boot_stamp(want_gl ? "  device scan done (promote)" : "  device scan done (acquire)");
    {
        static int dumped_once;
        if (!dumped_once) {
            dumped_once = 1;
            drm_dump_topology("at first display acquire");
            drm_dump_kmsg();
        }
    }

    int sm = drmSetMaster(drm_fd);                         /* implicit on a VT; may fail under X */
    if (sm)   /* 에러 — 항상.  이어지는 modeset 이 실패하는 이유가 대개 이것이다(X/Wayland 가 master) */
        serial_printf("[drm] drmSetMaster failed (%a), is_master=%d\n",
                      strerror(errno), (INT64)drmIsMaster(drm_fd));
    else
        debug_printf(DBG_CLS_DRM, "[drm-diag] drmSetMaster ok, is_master=%d\n",
                     (INT64)drmIsMaster(drm_fd));

    /* On the firmware device, insist on the contracted connector: it usually has
     * only the one output the firmware lit, and substituting a different monitor
     * is the violation we are fixing.  Falling back is fine on the GPU's device,
     * which sees every connector. */
    /* strict_want refuses to substitute a monitor for the one the monitor host pick named.
     * On the firmware device that is right while a GPU driver is still coming: the
     * contracted connector is simply not on this device yet, and drawing on
     * simpledrm's only output would be the substitution we are refusing.
     *
     * ★But it stops being right once no driver is coming.  simpledrm exposes ONE
     * connector, typed Unknown with no EDID (simpledrm.c: DRM_MODE_CONNECTOR_
     * Unknown), so the monitor host pick can never match it — not because the monitor is
     * wrong but because nothing here can be identified at all.  Holding the
     * contract then means refusing forever, and the machine runs headless for the
     * session; worse, the setting that caused it can only be changed from a UI
     * that needs a screen, so the only way out is editing /SETUP.INI from another
     * OS.  A contract that cannot be evaluated should not cost the display. */
    BOOLEAN strict = took_firmware;
    if (took_firmware && firmware_device_is_final()) {
        const char *pin = manager_run() ? NULL : display_want(NULL);
        strict = FALSE;
        if (pin) {
            static int announced;
            if (!announced) {
                announced = 1;
                serial_printf("[drm] host='%a' cannot be honoured: no GPU driver "
                              "bound, and the firmware framebuffer exposes one unnamed "
                              "output.  Using it anyway -- the picture may be on a "
                              "different monitor than configured.\n",
                              pin);
            }
        }
    }
    if (pick_output(strict, took_firmware) != 0) { g_no_output = !accept_firmware || !took_firmware; goto fail; }
    uint32_t w = g_mode.hdisplay, h = g_mode.vdisplay;

    /* ---- PAINT BEFORE MODESET ------------------------------------------
     * The scanout target we are about to install must already hold the right
     * pixels when the CRTC starts scanning it.  Setting the mode first and
     * painting afterwards puts an unpainted buffer on screen until whenever the
     * next present happens — and during POST presents are sparse (one per
     * checklist step), so that "one frame" was really hundreds of ms of black.
     *
     * So: publish the new target in fb.* -> compose one frame into it ->
     * modeset with the buffer we just painted.  postfx repaints in full because
     * fb.draw changed (its buffer-swap check), and the display policy is
     * unchanged across the handoff, so the painted frame is pixel-identical to
     * what efifb was already showing.  The transition becomes unobservable
     * rather than merely short. */
    old_w = fb.width; old_h = fb.height;                  /* for the divergence check */
    old_backbuf = fb.backbuf;

    /* KEEP THE COMPOSITION BUFFER.  fb.backbuf plays the identical role on both
     * sides of the handoff — a w*h XRGB8888 staging buffer that postfx composes
     * into; only fb_flush's SINK changes (memcpy to /dev/fb0 -> dumb copy+flip
     * or GL).  The promote is a transport change, and by contract the geometry
     * is the same, so reallocating here would swap a buffer for an identical
     * one whose only difference is that it has lost the frame we already drew.
     *
     * That loss is what produced the black flicker (calloc'd buffer scanned out
     * before anything repainted it), and keeping the buffer removes it at the
     * source instead of compensating downstream: fb.draw does not change, so
     * postfx keeps its incremental dirty state and no full repaint is needed at
     * all.  Reallocate ONLY if the geometry actually differs — which is the bug
     * case flagged below, not the normal path. */
    if (fb.backbuf && old_w == w && old_h == h) {
        newbuf = fb.backbuf;                              /* reuse — nothing to undo */
    } else {
        newbuf = calloc((size_t)w * h, sizeof(UINT32));
        if (!newbuf) goto fail;
        fb.backbuf = newbuf; fb.width = w; fb.height = h;
        fb.pixels_per_line = w; fb.draw = newbuf; fb.draw_stride = w;
        fb_published = 1;          /* every failure path below must undo this */
    }
    fb.base = NULL; fb.swap_rb = FALSE;

    /* GPU 경로를 시도한다 (§5.4 "확대/AA/CRT 의 GPU offload").  서면 확대/AA/CRT
     * 가 fragment shader 로 가고 CPU→GPU memcpy 가 사라진다.  ★기본값 ON 이며
     * POSTFX_GL=0 이면 drm_gl_init 이 즉시 -1 을 리턴한다
     * (근거는 drm_gl.c 의 drm_gl_enabled 주석).
     * want_gl 은 "이 국면이 GL 을 시도해도 되는가"일 뿐 "GL 을 쓴다"가 아니다.
     *
     * 최초 modeset 도 GBM 버퍼로 한다 — dumb 으로 modeset 해놓고 GBM 버퍼로
     * page-flip 하면 두 버퍼의 포맷/modifier 가 달라 드라이버가 flip 을
     * 거부할 수 있다.  그래서 한 프레임을 GL 로 그려 첫 스캔아웃 버퍼를
     * 만들고 그걸로 CRTC 를 세운다 (검정이 아니라 실제 화면 내용으로). */
    if (want_gl) host_boot_stamp("  drm_gl_init begin (Mesa dlopen)");
    if (want_gl && drm_gl_init(drm_fd, w, h) == 0) {
        host_boot_stamp("  drm_gl_init done");
        glViewport(0, 0, (int)w, (int)h);
        present_paint_no_flush();                         /* EGL surface 를 채운다 */
        uint32_t first = drm_gl_swap_lock();
        if (first &&
            drmModeSetCrtc(drm_fd, g_crtc_id, first, 0, 0, &g_conn_id, 1, &g_mode) == 0) {
            drm_gl_retire();                              /* pending -> scanout */
            drm_gl_unbind();   /* 이후로는 present_frame 이 프레임마다 붙인다 */
            goto online;
        }
        serial_printf("[drm] GBM modeset failed (%a) -- falling back to dumb buffers\n",
                      first ? strerror(errno) : "no scanout buffer");
        drm_gl_shutdown();
    }

    if (create_dumb(w, h, &g_buf[0]) || create_dumb(w, h, &g_buf[1])) goto fail;
    dirty_mark_all();          /* fresh buffers hold nothing */
    present_paint_no_flush();                             /* CPU postfx -> fb.backbuf */
    for (UINT32 y = 0; y < h; y++)                        /* -> the buffer we modeset */
        memcpy(g_buf[0].map + (size_t)y * g_buf[0].pitch,
               fb.backbuf + (size_t)y * w, (size_t)w * FRAME_BYTES);
    if (drmModeSetCrtc(drm_fd, g_crtc_id, g_buf[0].fb_id, 0, 0, &g_conn_id, 1, &g_mode)) {
        serial_printf("[drm] modeset failed: %s\n", strerror(errno));
        goto fail;
    }
    /* §fb-mem-class — 실제 fb_flush 가 사는 국면에서 1회.  재는 대상은 front 가
     * 아니라 back(g_buf[1]) 이다 — 화면에 실린 버퍼는 건드리지 않는다. */
    probe_fb_memory_class(&g_buf[1], "scanout-live");
    g_front = 0;

online:;
    vt_graphics_on();
    /* The outputs we were not given: the Host Log, or off — never the kernel
     * console's frozen last frame.  On the GPU device only: the firmware device
     * has the one output, and the GPU device replaces it. */
    if (!took_firmware) drm_spare_takeover(drm_fd, g_crtc_id, g_conn_id);

    /* Upgrading firmware device -> GPU device changes the TRANSPORT, never the
     * display POLICY: scale / CRT / AA come from /SETUP.INI, and both devices ran
     * the same pick_output(), so they should land on the same monitor's preferred
     * mode and the geometry should be identical.  If it is not, the two devices
     * disagree about which output we were given — say so loudly; downstream clamps
     * exist to keep that from corrupting memory, not to make it acceptable. */
    if (g_disp == DISP_DRM && (old_w != w || old_h != h))
        serial_printf("[drm] BUG: display upgrade CHANGED the geometry %ux%u -> "
                      "%ux%u.  Both phases run pick_output() and should agree; "
                      "check the connector the firmware device offered vs. "
                      "connector %u picked here\n",
                      (UINT64)old_w, (UINT64)old_h, (UINT64)w, (UINT64)h,
                      (UINT64)g_conn_id);

    /* Only when we actually replaced it — on the normal (same-geometry) path
     * old_backbuf IS the live buffer we kept, and freeing it here would be a
     * use-after-free on every subsequent present. */
    if (old_backbuf && old_backbuf != fb.backbuf) free(old_backbuf);
    fb.initialized     = TRUE;
    g_on_firmware_dev  = took_firmware;
    serial_printf("[drm] display %a (%a): %ux%u @ connector %u, crtc %u (%a postfx) "
                  "t=%d ms (vmm+%d ms) driver=%a conns=%d after %d acquire attempts\n",
                  want_gl ? "PROMOTED" : "acquired",
                  took_firmware ? "firmware device" : "GPU device",
                  (UINT64)w, (UINT64)h, (UINT64)g_conn_id, (UINT64)g_crtc_id,
                  drm_gl_active() ? "GPU" : "CPU",
                  (UINT64)host_uptime_ms(), (UINT64)host_vmm_elapsed_ms(),
                  g_drv_name, (INT64)g_drv_conns, (INT64)g_drm_tries);

    /* Topology AFTER our modeset, and it is the half that has been missing.
     *
     * The dump at the device scan shows the state we inherited; on a multi-head
     * machine the question is what our takeover did to the outputs we did NOT
     * take.  Three failure logs from the same build showed both possible inherited
     * states — fbcon having lit crtc 73 and 77, and fbcon having lit nothing at all
     * — and the secondary monitor ended dark either way, which puts the cause after
     * this point and out of view of the earlier dump.
     *
     * What to read here: whether the other CRTC is still `on`, and whether it still
     * scans the framebuffer it did before.  Off means our modeset disabled it;
     * on with a different fb means fbcon's buffer went away; on with the same fb
     * means the scanout survived and the picture stopped for some other reason.
     * Those three want completely different fixes. */
    {
        static int dumped_after;
        if (!dumped_after) { dumped_after = 1; drm_dump_topology("after our first modeset"); }
    }
    return 0;

fail:
    /* We published the new draw target before painting it, so any failure after
     * that point has to put the old one back — otherwise the caller keeps
     * drawing into a buffer we are about to free. */
    if (fb_published) {
        fb.backbuf = old_backbuf; fb.width = old_w; fb.height = old_h;
        fb.pixels_per_line = old_w;
        fb.draw = old_backbuf; fb.draw_stride = old_w;
        free(newbuf);
    }
    if (drm_fd >= 0) { drmDropMaster(drm_fd); close(drm_fd); drm_fd = -1; }

    /* A firmware-device failure is NOT terminal: the contracted connector may
     * simply not be on that device yet (strict pick_output), or it may not be
     * modesettable.  Either way the GPU's device can still honour the contract
     * later, so leave the retry open and let the kernel console keep the screen
     * meanwhile.  Only a failure on the GPU's device is the end of the line. */
    if (accept_firmware) return -1;

    /* We had the GPU device but couldn't drive it (master/modeset/dumb).  That
     * won't fix itself this session — latch so host_display_ensure stops
     * retrying (no per-frame modeset storm) and the guest runs headless. */
    g_drm_giveup = 1;
    serial_printf(g_no_output ? "[drm] no monitor connected -- running on without one until one is\n"
                              : "[drm] no DRM master / modeset unavailable -- running headless "
                                "(the real-HW display path needs a VT as root)\n");
    return -1;
}

/* Called every present tick (worker thread).  efifb-first, then promote to the
 * GPU's DRM as soon as its driver shows up (host_display_promote sets g_want_drm,
 * early in vmm_main).  The promote now lands MID-POST by design: waiting for it
 * before drawing anything cost seconds of blank screen on a slow GPU probe, so we
 * accept one resolution change instead.  Safe to run against a concurrent POST
 * draw because present_tick holds the `presenting` guard across this call, the
 * same guard present_now takes — the two can never interleave. */
/* Is a real (non-firmware, non-virtual) DRM device up and usable yet?
 *
 * Probing is separate from acting on the answer because both axes below need it,
 * and because probing must happen BEFORE anything is torn down — releasing first
 * would blank a screen we are successfully driving, once per failed retry. */
static int gpu_device_ready(void)
{
    for (int i = 0; i < 8; i++) {
        char path[32];
        snprintf(path, sizeof path, "/dev/dri/card%d", i);
        int fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        drmVersion *v = drmGetVersion(fd);
        int usable = v && v->name && strcmp(v->name, "simpledrm") != 0 &&
                                      strcmp(v->name, "vkms") != 0;
        if (v) drmFreeVersion(v);
        if (usable) {
            drmModeRes *r = drmModeGetResources(fd);
            usable = r && r->count_connectors > 0;
            if (r) drmModeFreeResources(r);
        }
        /* §multi-gpu: a card with no monitor on it is not the one to move to — the
         * graphics card that has it may still be probing.  Called every tick, so the
         * EDID-reading probe runs at most once a second. */
        if (usable) {
            static UINT64 probed_ms[8];
            UINT64 now = host_uptime_ms();
            BOOLEAN probe = !probed_ms[i] || now - probed_ms[i] >= 1000;
            if (probe) probed_ms[i] = now ? now : 1;
            usable = card_rank(fd, NULL, probe) > 0;
        }
        close(fd);
        if (usable) return 1;
    }
    return 0;
}

/* Move from the firmware device to the GPU's, with dumb buffers and CPU postfx.
 * Returns 0 if we are now on the GPU device.
 *
 * No GL here on purpose — see the two-axis note in host_display_ensure.  This has
 * to be the cheap half so our content is back on screen within a present tick. */
static int drm_move_to_gpu_device(void)
{
    UINT32 *keep = fb.backbuf;                            /* survives the re-acquire */
    drm_release_device();
    if (drm_bringup(FALSE, FALSE) == 0) { g_disp = DISP_DRM; return 0; }

    /* Could not take the GPU device.  Falling back to the firmware device rarely
     * works — the kernel destroys simpledrm once the real driver claims the
     * aperture — so this mostly ends headless, with the guest still running. */
    fb.backbuf = keep;
    if (drm_bringup(TRUE, FALSE) == 0) g_disp = DISP_DRM;
    else { g_disp = DISP_NONE; fb.initialized = FALSE; }
    return -1;
}

/* May we put the POST on the FIRMWARE framebuffer, or should we wait for the real
 * driver?
 *
 * Taking simpledrm gets a picture up sooner, but only if nothing takes it away
 * again.  A GPU driver removes the firmware framebuffer at the START of its probe
 * and is not usable until the END — measured on Coffee Lake, i915 destroyed
 * simpledrm at k=2938 ms and only finished at k=3684 ms.  For those 746 ms no DRM
 * device on the machine can display anything; it is the driver's window, not our
 * latency, and no amount of polling shortens it.
 *
 * That window is not new.  With the drivers builtin it fell during kernel init,
 * while the boot log was the only thing on screen, and nobody could see it.  Once
 * the drivers moved to META the probe moved with them — behind the boot-disk poll
 * and the mount — so the window now falls AFTER we have already drawn the POST,
 * and shows up as the screen being taken away for over a second.
 *
 * So when a GPU driver is on its way, draw nothing yet.  The kernel console keeps
 * the screen (exactly the phase-1 contract: an output we do not own is not ours),
 * and the first thing we display is on the device that will still be there.  Later
 * first pixel, but continuous — which is the trade this machine asked for.
 *
 * PID 1 sets GPU_PENDING to a marker path before it starts probing and creates
 * that path when it is done.  Waiting is bounded regardless: a probe that hangs, or
 * a GPU with no driver of ours, must not cost the display for the whole session. */
static BOOLEAN firmware_device_acceptable(void)
{
    static int announced;
    const char *marker = getenv("GPU_PENDING");

    if (!marker || !*marker) return TRUE;      /* no driver coming — take what we have */
    if (access(marker, F_OK) == 0) return TRUE;         /* probing finished */

    UINT64 waited = host_vmm_elapsed_ms();
    if (waited != (UINT64)-1 && waited > 10000) {
        if (!announced) {
            announced = 1;
            serial_printf("[drm] GPU probe still unfinished %d ms in -- taking the "
                          "firmware framebuffer after all; expect the screen to drop "
                          "briefly if a driver does arrive later\n", (UINT64)waited);
        }
        return TRUE;
    }
    return FALSE;
}

/* ---- §mon-follow (2026-12-30 user): the picture moves to another output ----------------------------------------
 *
 * On the present thread, between two frames, under its `presenting` guard (like the promotion).  The device, the GBM
 * device and the EGL context stay; only what belongs to one output is made again — the CRTC, and with another picture
 * size the composition buffer and the scanout surfaces.  The renderer already takes a size that changes while it runs
 * (fb_geom_gen: the box window does it all the time).
 *
 * What is remembered as the session's own output (g_conn_name · g_conn_spec) is not touched: that is where the picture
 * goes back to, and no setting changes. */
static UINT32 g_geom_gen;
UINT32 fb_geom_gen(void) { return __atomic_load_n(&g_geom_gen, __ATOMIC_ACQUIRE); }
static void head2_drop(void);

uint32_t host_drm_conn_now(void) { return __atomic_load_n(&g_conn_id, __ATOMIC_ACQUIRE); }
int host_drm_home(const display_cand_t *cand, const uint32_t *id, int n)
{
    const char *want = display_want(NULL);
    int k = want ? display_pref_pick(want, cand, n) : -1;
    for (int i = 0; i < n && k < 0; i++) if (g_conn_name[0] && ci_eq(cand[i].conn, g_conn_name)) k = i;
    (void)id;
    return k;
}

static void free_dumb(struct dumb *d)
{
    if (d->map)   munmap(d->map, d->size);
    if (d->fb_id) drmModeRmFB(drm_fd, d->fb_id);
    if (d->handle) {
        struct drm_mode_destroy_dumb x; memset(&x, 0, sizeof x);
        x.handle = d->handle;
        drmIoctl(drm_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &x);
    }
    memset(d, 0, sizeof *d);
}

static void output_move(uint32_t conn)
{
    const UINT64 t0 = host_uptime_ms();
    head2_drop();
    drm_spare_stop();
    drain_flip();                                         /* the last frame's completion, or 100 ms */
    g_flip_pending = 0; g_flip_wait_since_ms = 0;
    drm_gl_retire();

    drmModeSetCrtc(drm_fd, g_crtc_id, 0, 0, 0, NULL, 0, NULL);        /* frees the CRTC — the new output may need this very one */
    drmModeConnector *c = drmModeGetConnectorCurrent(drm_fd, conn);
    drmModeRes *res = drmModeGetResources(drm_fd);
    uint32_t crtc = c && res && c->count_modes > 0 ? pick_crtc_for(res, c) : 0;
    display_cand_t d; memset(&d, 0, sizeof d);
    if (crtc) { g_mode = c->modes[0]; conn_cand(c, &d); }
    if (c) drmModeFreeConnector(c);
    if (res) drmModeFreeResources(res);
    if (!crtc) { serial_printf("[drm] output %u cannot be lit (gone again?)\n", (UINT64)conn); return; }
    __atomic_store_n(&g_conn_id, conn, __ATOMIC_RELEASE);
    g_crtc_id = crtc;

    const uint32_t w = g_mode.hdisplay, h = g_mode.vdisplay;
    const BOOLEAN resized = w != fb.width || h != fb.height;
    if (resized) {
        UINT32 *nb = calloc((size_t)w * h, sizeof(UINT32));
        if (!nb) { serial_printf("[drm] no memory for %ux%u\n", (UINT64)w, (UINT64)h); return; }
        UINT32 *ob = fb.backbuf;
        fb.backbuf = nb; fb.width = w; fb.height = h;
        fb.pixels_per_line = w; fb.draw = nb; fb.draw_stride = w;
        free(ob);
        __atomic_add_fetch(&g_geom_gen, 1, __ATOMIC_RELEASE);
    }
    uint32_t first = 0;
    if (drm_gl_active() && (!resized || drm_gl_resize(w, h) == 0)) {
        drm_gl_bind();
        glViewport(0, 0, (int)w, (int)h);
        present_paint_no_flush();
        first = drm_gl_swap_lock();
    } else {                                              /* the CPU path (POSTFX_GL=0, or the surface could not be made) */
        if (resized || !g_buf[0].map) {
            for (int i = 0; i < 2; i++) free_dumb(&g_buf[i]);
            if (create_dumb(w, h, &g_buf[0]) || create_dumb(w, h, &g_buf[1])) { serial_printf("[drm] no %ux%u buffer\n", (UINT64)w, (UINT64)h); return; }
        }
        dirty_mark_all();
        present_paint_no_flush();
        for (UINT32 y = 0; y < h; y++)
            memcpy(g_buf[0].map + (size_t)y * g_buf[0].pitch, fb.backbuf + (size_t)y * w, (size_t)w * FRAME_BYTES);
        g_front = 0;
        first = g_buf[0].fb_id;
    }
    const int bad = !first || drmModeSetCrtc(drm_fd, g_crtc_id, first, 0, 0, &g_conn_id, 1, &g_mode);
    if (bad) serial_printf("[drm] %a: modeset failed (%a)\n", d.conn, first ? strerror(errno) : "no scanout buffer");
    if (drm_gl_active()) { drm_gl_retire(); drm_gl_unbind(); }
    snprintf(g_conn_here, sizeof g_conn_here, "%s", d.conn);
    drm_spare_takeover(drm_fd, g_crtc_id, g_conn_id);
    serial_printf("[drm] picture on %a now: %ux%u, crtc %u, %a postfx (%d ms)%a%a\n", d.conn, (UINT64)w, (UINT64)h, (UINT64)g_crtc_id,
                  drm_gl_active() ? "GPU" : "CPU", (INT64)(host_uptime_ms() - t0),
                  ci_eq(d.conn, g_conn_name) ? "" : " -- until this monitor is back: ", ci_eq(d.conn, g_conn_name) ? "" : g_conn_name);
}

static void output_follow(void)
{
    if (g_on_firmware_dev || g_disp != DISP_DRM) return;
    static int started;
    if (!started) {
        started = 1;
        const char *e = getenv("MON_FOLLOW");             /* 0 = the picture stays on its output, whatever is plugged in */
        if (!(e && e[0] == '0')) drm_follow_start(drm_fd);
    }
    uint32_t conn;
    switch (drm_follow_take(&conn)) {
    case DRM_FOLLOW_MOVE:   output_move(conn); break;
    case DRM_FOLLOW_SPARES: head2_drop(); drm_spare_stop(); drm_spare_takeover(drm_fd, g_crtc_id, g_conn_id); break;
    }
}

void host_display_ensure(void)
{
    if (g_drm_giveup) {                                   /* headless this session… */
        static UINT64 last;
        UINT64 now = host_uptime_ms();
        if (!g_no_output || now - last < 1000) return;
        last = now;
        if (!gpu_device_ready()) return;
        serial_printf("[drm] a monitor is connected now\n");      /* …unless what was missing is a monitor (§mon-follow) */
        g_drm_giveup = 0; g_no_output = 0; g_disp = DISP_NONE;
    }

    /* ---- Phase 1: OWN AN OUTPUT, cheaply ----------------------------------
     * Take whatever device can honour the contract, firmware device included,
     * and drive it with dumb buffers + CPU postfx.  No GL here: a CRTC and a
     * dumb buffer are all a picture needs, while GL drags in Mesa's dlopen half
     * off META.  Until this succeeds we draw NOTHING — the kernel console keeps
     * the screen, which is correct: an output we do not own is not ours. */
    if (g_disp == DISP_NONE) {
        g_drm_tries++;
        if (drm_bringup(firmware_device_acceptable(), FALSE) == 0) {
            g_disp = DISP_DRM;
            /* 화면이 생겼고 이 장치를 계속 쓸 것이라면, 지금부터 GL 을 미리
             * 세운다.  ★firmware 장치일 때는 던지지 않는다 — 곧 GPU 장치로
             * 옮겨갈 것이고, 준비물은 (fd, w, h) 에 묶여 있어 그대로 버려진다.
             *
             * 여기가 가장 이른 지점인 것이 중요하다: 이 뒤로 POST 는 메모리
             * 카운트업(~0.48 s)과 디스크/백엔드 OK(~0.6 s)를 그리는데, 그
             * 1 s 남짓이 Mesa dlopen 2.88 s 와 겹쳐야 승격 때 기다릴 게 남지
             * 않는다. */
            if (!g_on_firmware_dev) drm_gl_prepare(drm_fd, fb.width, fb.height);
        }
        return;
    }

    if (g_promoted) { output_follow(); return; }          /* renderer settled */

    /* ---- Device axis: leave the firmware device the moment the GPU's is up ---
     * This does NOT wait for g_want_drm, and that separation is the fix for a
     * regression that only appears when the GPU drivers are modules.
     *
     * The firmware device does not survive the real driver: the kernel destroys
     * simpledrm as soon as amdgpu/i915/nouveau claims the GPU's PCI aperture, and
     * fbcon binds to the device that replaces it.  Whoever modesets last owns the
     * screen, so from that instant until we re-acquire, the display shows the
     * kernel log.  Gating this on g_want_drm meant waiting for the POST to reach
     * its graphics-acceleration step — measured on hardware at t=4.7 s against a
     * module load finishing near t=2.5 s, i.e. over two seconds of kernel log in
     * the middle of the boot screen.
     *
     * The renderer handoff below still waits for the POST, because that is what
     * the "Initializing Graphics Acceleration" line is reporting.  Only the device
     * move is urgent, and it is cheap: dumb buffers, no Mesa. */
    if (g_on_firmware_dev && gpu_device_ready()) {
        g_drm_tries++;
        host_boot_stamp("  device move: firmware -> GPU (dumb, pre-handoff)");
        /* 이제 장치가 확정됐다 (모드도 이때 정해진다) — 준비물을 여기서
         * 던진다.  위 acquire 에서 던지지 않은 경로가 바로 이것이다. */
        if (drm_move_to_gpu_device() == 0)
            drm_gl_prepare(drm_fd, fb.width, fb.height);
        /* Second kernel-log dump, and the only one that can explain a flicker.
         * The dump at first acquire happens BEFORE any of this — it cannot show
         * simpledrm being destroyed, the real driver binding, or fbcon taking the
         * device that replaced it, which is exactly the sequence that decides how
         * long the screen was not ours.  Bare metal has no serial (make-install-dir --bare-metal strips
         * console=ttyS0), so the Host Log is the only way this reaches us, and a
         * missing dump costs a whole USB-write-and-walk to re-run. */
        drm_dump_kmsg();
        /* Deliberately NOT g_promoted: the RENDERER upgrade still owes us a pass,
         * and it happens in place once the POST reaches the handoff. */
        return;
    }

    if (!g_want_drm) { output_follow(); return; }         /* hold CPU until the handoff — the Manager never asks for it (§mgr-no-gpu) */

    /* ---- Phase 2: PROMOTE THE RENDERER ------------------------------------
     * Same contract, same monitor — only the way pixels reach it changes: CPU
     * postfx into a dumb buffer becomes the GBM/EGL scanout, and if we were on
     * the firmware device we move to the real GPU's at the same time.
     *
     * The axis here is the RENDERER, not the device.  Making it the device was
     * wrong for the ordinary case: on a machine whose GPU driver is up before
     * the VMM even starts there IS no firmware device left to move off, so
     * "promotion" never happened and phase 1 silently did GL too. */
    g_drm_tries++;
    {
        /* Still on the firmware device and no GPU device yet: keep drawing with
         * what we have and try again next tick.  This is not a blank screen, so
         * the only thing the bound below protects is a per-tick rescan.
         *
         * (If a GPU device WERE up we would not be here — the device axis above
         * moves off the firmware device without waiting for this handoff.) */
        if (g_on_firmware_dev && !gpu_device_ready()) goto wait_gpu;

        if (!g_on_firmware_dev) {
            /* Already on the device we want — the ordinary case once the GPU
             * driver is up before the VMM.  Upgrade the renderer in place and
             * never surrender the screen; failure just leaves CPU postfx. */
            host_boot_stamp("  promote: GL in place (device kept)");
            drm_promote_gl_in_place();
            g_promoted = 1;
            /* Once more after the renderer switch: the GBM scanout replaces the
             * framebuffer on our CRTC, so if that is what takes the other outputs
             * down it shows up here and not at the modeset above. */
            drm_dump_topology("after GL promote");
            /* And the kernel's own log again.  The first dump runs at the acquire
             * and nothing has replayed kmsg since, so every kernel message from
             * our takeover onward has been invisible — which is precisely the
             * window the secondary-monitor blanking lives in.  Same-build boots
             * that succeed and fail are byte-identical in everything we currently
             * record, so the next thing to read is what the KERNEL said after we
             * stopped listening. */
            drm_dump_kmsg();
            serial_printf("[drm] display PROMOTED in place: %ux%u (%a postfx) "
                          "t=%d ms (vmm+%d ms)\n",
                          (UINT64)fb.width, (UINT64)fb.height,
                          drm_gl_active() ? "GPU" : "CPU",
                          (UINT64)host_uptime_ms(), (UINT64)host_vmm_elapsed_ms());
            return;
        }

        /* Still on the firmware device with a GPU device now up.  The device axis
         * above normally does this move well before the handoff, so reaching here
         * means the GPU appeared in the same tick — take the same two steps it
         * would have, never the old single drm_bringup(FALSE, TRUE).
         *
         * ★That single call was the regression.  It acquired the GPU device AND
         * initialised GL before the first modeset — and drm_gl_init is where Mesa's
         * dlopen half comes off META, 5.41 s on hardware.  Holding master does not
         * change what is on screen; only a modeset does.  So for those 5.4 s the
         * CRTC kept scanning out fbcon's framebuffer on the freshly-probed GPU
         * device, and the kernel log sat in the middle of the boot screen.
         *
         * 1397267 fixed exactly this for the in-place path ("prepare the new
         * renderer fully, THEN switch").  This branch kept the old ordering because
         * nothing exercised it: with the GPU drivers builtin the VMM always started
         * on the GPU device, so g_on_firmware_dev was never true on real hardware.
         * Making them modules routed execution here for the first time and the old
         * bug surfaced unchanged. */
        host_boot_stamp("  promote: device move + GL in place (same tick)");
        if (drm_move_to_gpu_device() == 0) drm_promote_gl_in_place();
        g_promoted = 1;
        return;
    }

wait_gpu:
    {
        static struct timespec t0; static int t0_set;
        struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
        if (!t0_set) { t0 = now; t0_set = 1; }
        long ms = (now.tv_sec - t0.tv_sec) * 1000 + (now.tv_nsec - t0.tv_nsec) / 1000000;
        if (ms > 4000) {
            g_promoted = 1;                               /* stop rescanning */
            serial_printf("[drm] no GPU DRM %d ms after promote (t=%d ms, vmm+%d ms, "
                          "%d acquire attempts) -- staying on the firmware device "
                          "with CPU postfx; the display is ours either way\n",
                          (INT64)ms, (UINT64)host_uptime_ms(), (UINT64)host_vmm_elapsed_ms(),
                          (INT64)g_drm_tries);
        }
    }
}

/* present.c 의 weak seam — GPU 경로일 때만 의미가 있다. */
void host_display_gl_bind(void)   { drm_gl_bind(); }
void host_display_gl_unbind(void) { drm_gl_unbind(); }

/* Allow promotion from the firmware framebuffer to the GPU's accelerated DRM.
 * Called early in vmm_main (right after host-side init) — NOT at the POST->guest
 * handoff; the old comment here said "after ui_boot_done" and was already stale. */
void host_display_promote(void) { g_want_drm = 1; }

/* Will this backend attempt GPU acceleration at all?  The POST asks so it can
 * leave the "Initializing Graphics Acceleration" line off the checklist entirely
 * when the answer is no — a checklist item for work that never happens is a lie,
 * and one that sits at OK having probed nothing is a worse one.
 *
 * Delegated to drm_gl_enabled() rather than re-read here: one gate, one owner.
 * Note this asks only about the RENDERER axis.  The device move (firmware
 * simpledrm -> GPU) is not optional and does not run through here — it is phase 1
 * of host_display_ensure, ungated by the handoff on purpose. */
int host_display_accel_enabled(void) { return drm_gl_enabled(); }

/* ---- Pre-GPU-driver gap (DESIGN §2.1): no boot splash, and no gap-filling of
 * any kind.  Before we own an output we draw nothing at all and the kernel's own
 * console keeps the screen; the moment we own one — the firmware's device or the
 * GPU's, whichever can honour the display contract first — the POST renders
 * there and nowhere else.  No splash_tick is defined here; present_tick's weak
 * no-op stands. ---- */

/* Vestigial.  There is no splash phase any more: either we own an output and
 * draw on it, or we own nothing and draw nothing.  Kept because present.c
 * declares the seam weakly for backends that still have one. */
int host_display_in_splash(void) { return 0; }

/* TRUE once we OWN an output and may draw on it.  There is only one predicate
 * now — the old online/settled split existed because "a framebuffer exists"
 * (efifb mmap'd) and "the screen is ours" (DRM master + our modeset) were
 * different things, and drawing on the first of those is exactly the contract
 * violation this backend was rebuilt to remove.  With both phases acquiring the
 * output the same way, existing and owning coincide. */
int host_display_settled(void)
{
    return fb.initialized;
}

/* TRUE once the renderer promotion has finished — succeeded, fallen back, or
 * given up.  The POST waits on this so the 5+ s of drm_gl_init happens with its
 * checklist line ON SCREEN, instead of behind the first ui_boot_present(). */
int host_display_promoted(void)
{
    return g_promoted || g_drm_giveup;
}

/* §submit-phase — 커널이 이벤트에 실어 주는 것을 그대로 쓴다.
 *
 * `s`/`us` 는 플립이 «적용된 vblank» 의 시각(CLOCK_MONOTONIC), `seq` 는 그 vblank 의
 * 시퀀스 번호다.  둘 다 이 파일이 여태 `(void)` 로 버리고 있었다 — 그러면서 위상은
 * 「우리 1 kHz poll 이 알아챈 시각」으로 재고 있었으니, 판정에 poke 슬롭 0~1 ms 가
 * 섞였다.  커널이 진짜 vblank 시계를 주는데 쓰지 않을 이유가 없다.
 *
 * seq 증분은 덤이 아니라 핵심이다: 1 이면 매 refresh 를 다 받았고 2 면 «흘렸다» —
 * draw_dt 로 추측하던 것을 커널 카운터로 확정한다. */
static UINT64 g_vbl_us;          /* 직전 vblank 시각 (CLOCK_MONOTONIC, µs) */
static unsigned g_vbl_seq;       /* 직전 vblank 시퀀스 */
static int      g_vbl_seen;
static UINT64 g_vbl_gap;         /* 마지막 증분 (refresh 수) */
static UINT64 g_vbl_period_sum;  /* 실측 주기 누적 — 모드에서 유도한 값 검증용 */
static UINT64 g_vbl_period_n;
static int    g_vbl_seq_derived;  /* 커널 seq 가 안 올라가 시각으로 유도했나 */

static UINT64 mono_us(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) return 0;
    return (UINT64)ts.tv_sec * 1000000ULL + (UINT64)(ts.tv_nsec / 1000);
}

/* §late-pick (render/fb.h) — compose just before the next flip deadline, not when
 * the last flip completes.  Completing IS a vblank; composing then and flipping
 * puts the frame on the NEXT vblank, a whole refresh later, with the guest frames
 * published meanwhile left for the one after.  The deadline is predicted from
 * the last completion's kernel timestamp and the mode's exact period; the kernel
 * stamps the end of vblank (first active line), so the flip must be in a vblank
 * length earlier.  The slot opens `lead` before that: the compose→flip cost seen
 * lately plus a margin that grows on a miss (the flip landed a refresh late — not
 * a tear, the frame just waits) and decays while none happen.
 * On by default · LATE_PICK=0 turns it off · LATE_PICK_LEAD_US=<us> fixes the lead.
 *
 * ★History: first off by default (10-31, 36 % of flips missed — the flip call
 * blocked ~16 ms).  That block was fbcon's dirtyfb commit holding the modeset
 * locks (§vt-graphics, fc6f5caf), not this scheme.  With it gone (10-31, DH4PK ·
 * amdgpu 1920x1080@60): off 16.3 ms compose→shown; on, GL postfx 5.3~6.6 ms with
 * 0.3 % missed, CPU postfx 7.8~9.6 ms (lead capped at half a refresh) 1.5 %. */
static int    g_lp_on = -1;
static INT64  g_lp_fixed = -1;
static UINT64 g_lp_cost_hi;           /* compose→flip cost, slow-decaying high water (µs) */
static UINT64 g_lp_margin = 1000;     /* µs */
static UINT64 g_lp_t_compose;         /* mono µs at compose start */
static UINT64 g_lp_target;            /* predicted end-of-vblank the flip is meant for */
static UINT64 g_lp_flips, g_lp_miss, g_lp_since_miss;
static UINT64 g_lp_show_sum, g_lp_show_n;   /* compose start → the vblank it went out on (µs) */
static UINT64 lp_vblank_len_us(void)
{
    if (!g_mode.clock || g_mode.vtotal <= g_mode.vdisplay) return 0;
    return (UINT64)(g_mode.vtotal - g_mode.vdisplay) * (UINT64)g_mode.htotal * 1000ULL / (UINT64)g_mode.clock;
}
static UINT64 lp_lead_us(void)
{
    if (g_lp_fixed >= 0) return (UINT64)g_lp_fixed;
    UINT64 p = fb_display_period_us(), l = g_lp_cost_hi + g_lp_margin;
    if (l < 1500) l = 1500;
    if (p && l > p / 2) l = p / 2;
    return l;
}
/* the next end-of-vblank after `now`, from the last one seen */
static UINT64 lp_next_vblank(UINT64 now)
{
    UINT64 p = fb_display_period_us();
    if (!p || !g_vbl_seen || now < g_vbl_us) return 0;
    return g_vbl_us + ((now - g_vbl_us) / p + 1) * p;
}
BOOLEAN fb_present_slot_open(void)
{
    if (g_lp_on < 0) {
        const char *e = getenv("LATE_PICK");
        g_lp_on = !(e && *e == '0');                    /* on by default — see above */
        const char *l = getenv("LATE_PICK_LEAD_US");
        if (l && *l) g_lp_fixed = (INT64)strtoull(l, NULL, 0);
        serial_printf("[drm] §late-pick %a%a\n", g_lp_on ? "on" : "off (LATE_PICK=0)",
                      g_lp_fixed >= 0 ? " · lead fixed" : "");
    }
    if (!g_lp_on || !g_vbl_seen) return TRUE;
    UINT64 now = mono_us(), next = lp_next_vblank(now);
    if (!next) return TRUE;
    UINT64 deadline = next - lp_vblank_len_us();
    if (now >= deadline) return FALSE;                  /* too late for this one — wait for the next */
    return now + lp_lead_us() >= deadline;
}
void fb_present_compose_begin(void)
{
    g_lp_t_compose = mono_us();
    g_lp_target = (g_lp_on == 1 && g_vbl_seen) ? lp_next_vblank(g_lp_t_compose) : 0;
}
/* §flip-stack — DRM_FLIP_STACK=1: where does a blocking drmModePageFlip wait?
 * The call sometimes holds the presenter 12-16 ms (once 150 ms) on amdgpu
 * (project note «DRM 판 플립 호출 블록»).  A watchdog thread looks at the call
 * every ms; at 3 ms and again at 10 ms in the same call it copies the calling
 * thread's kernel stack (/proc/self/task/<tid>/stack — this tier runs as root)
 * into the log, first 24 calls.  Every call over 3 ms also logs its length and
 * where in the refresh it started.  At the 3 ms sample of the first 8 calls it
 * also dumps every other task whose kernel stack is in DRM/amdgpu code — the
 * first run (10-31) showed the call always waiting in drm_modeset_lock, so the
 * question is who holds it. */
#include <pthread.h>
#include <sys/syscall.h>
static volatile UINT64 g_fs_t0;          /* mono µs the current flip call started, 0 = none */
static volatile pid_t  g_fs_tid;
static int g_fs_on = -1;
static UINT64 g_fs_dumps;
static void fs_dump(UINT64 at_us)
{
    char path[64], buf[2048];
    snprintf(path, sizeof path, "/proc/self/task/%d/stack", (int)g_fs_tid);
    int fd = open(path, O_RDONLY);
    if (fd < 0) { serial_printf("[drm] §flip-stack: %a unreadable (root?)\n", path); return; }
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return;
    buf[n] = 0;
    serial_printf("[drm] §flip-stack call #%u blocked %u us — kernel stack:\n", g_fs_dumps, at_us);
    for (char *l = strtok(buf, "\n"); l; l = strtok(NULL, "\n")) serial_printf("[drm]   %a\n", l);
}
/* who holds the lock: every other task on the machine whose kernel stack is in
 * DRM / amdgpu code at that moment (first 8 calls, at the 3 ms sample) */
#include <dirent.h>
static void fs_dump_others(void)
{
    char path[600], buf[2048], comm[32];
    DIR *pd = opendir("/proc");
    if (!pd) return;
    struct dirent *pe;
    while ((pe = readdir(pd))) {
        if (pe->d_name[0] < '0' || pe->d_name[0] > '9') continue;
        snprintf(path, sizeof path, "/proc/%s/task", pe->d_name);
        DIR *td = opendir(path);
        if (!td) continue;
        struct dirent *te;
        while ((te = readdir(td))) {
            if (te->d_name[0] < '0' || te->d_name[0] > '9') continue;
            if (atoi(te->d_name) == (int)g_fs_tid) continue;
            snprintf(path, sizeof path, "/proc/%s/task/%s/stack", pe->d_name, te->d_name);
            int fd = open(path, O_RDONLY);
            if (fd < 0) continue;
            ssize_t n = read(fd, buf, sizeof buf - 1);
            close(fd);
            if (n <= 0) continue;
            buf[n] = 0;
            if (!strstr(buf, "drm") && !strstr(buf, "amdgpu") && !strstr(buf, "dm_") && !strstr(buf, "dc_"))
                continue;
            comm[0] = 0;
            snprintf(path, sizeof path, "/proc/%s/task/%s/comm", pe->d_name, te->d_name);
            fd = open(path, O_RDONLY);
            if (fd >= 0) { ssize_t c = read(fd, comm, sizeof comm - 1); close(fd);
                           comm[c > 0 ? c : 0] = 0; char *nl = strchr(comm, '\n'); if (nl) *nl = 0; }
            serial_printf("[drm] §flip-stack   other task %a/%a (%a):\n", pe->d_name, te->d_name, comm);
            for (char *l = buf, *e; *l; l = e) {
                e = strchr(l, '\n');
                if (e) *e++ = 0; else e = l + strlen(l);
                serial_printf("[drm]     %a\n", l);
            }
        }
        closedir(td);
    }
    closedir(pd);
}
static void *fs_watch(void *arg)
{
    (void)arg;
    UINT64 call = 0;       /* t0 of the call being watched */
    int    taken = 0;      /* samples taken in it: 0, 1 (3 ms), 2 (10 ms) */
    for (;;) {
        usleep(1000);
        UINT64 t0 = g_fs_t0;
        if (!t0 || g_fs_dumps >= 24) continue;
        if (t0 != call) { call = t0; taken = 0; }
        UINT64 d = mono_us() - t0;
        if ((taken == 0 && d >= 3000) || (taken == 1 && d >= 10000)) {
            if (taken == 0) g_fs_dumps++;          /* one count per call */
            taken++;
            fs_dump(d);
            if (taken == 1 && g_fs_dumps <= 8) fs_dump_others();
        }
    }
    return NULL;
}
static int flip_call(uint32_t crtc, uint32_t fb, uint32_t flags, void *data)
{
    if (g_fs_on < 0) {
        const char *e = getenv("DRM_FLIP_STACK");
        g_fs_on = (e && *e == '1');
        if (g_fs_on) { pthread_t th; if (pthread_create(&th, NULL, fs_watch, NULL) == 0) pthread_detach(th);
                       serial_printf("[drm] §flip-stack on — kernel stack of flip calls blocked ≥3 ms\n"); }
    }
    if (!g_fs_on) return drmModePageFlip(drm_fd, crtc, fb, flags, data);
    UINT64 p = fb_display_period_us(), t0 = mono_us();
    UINT64 phase = (g_vbl_seen && p && t0 > g_vbl_us) ? (t0 - g_vbl_us) % p : 0;
    g_fs_tid = (pid_t)syscall(SYS_gettid);
    g_fs_t0 = t0;
    int r = drmModePageFlip(drm_fd, crtc, fb, flags, data);
    g_fs_t0 = 0;
    UINT64 d = mono_us() - t0;
    if (d >= 3000)
        serial_printf("[drm] §flip-stack flip call %u us (started %u us after a vblank, period %u) r=%d\n",
                      d, phase, p, (INT64)r);
    return r;
}

/* at the drmModePageFlip call: the cost that the lead must cover */
static void lp_note_submit(void)
{
    if (!g_lp_target || !g_lp_t_compose) return;
    UINT64 c = mono_us() - g_lp_t_compose;
    if (c > g_lp_cost_hi) g_lp_cost_hi = c;
    else                  g_lp_cost_hi -= (g_lp_cost_hi - c) / 64;
}
/* at completion: did the flip make the vblank it was composed for? */
static void lp_note_done(UINT64 vbl)
{
    if (!g_lp_t_compose) return;
    if (vbl > g_lp_t_compose) { g_lp_show_sum += vbl - g_lp_t_compose; g_lp_show_n++; }
    g_lp_t_compose = 0;
    if (!g_lp_target) goto report;
    UINT64 p = fb_display_period_us();
    g_lp_flips++;
    if (p && vbl > g_lp_target + p / 2) {
        g_lp_miss++; g_lp_since_miss = 0;
        if (g_lp_margin < 4000) g_lp_margin += 500;
    } else if (++g_lp_since_miss >= 600 && g_lp_margin > 500) {
        g_lp_margin -= 100; g_lp_since_miss = 0;
    }
    g_lp_target = 0;
report:
    /* every 600 shown frames: how long a composed frame waited for its vblank —
     * the number §late-pick exists to shrink (LATE_PICK=0 prints it too) */
    if (g_lp_show_n >= 600) {
        serial_printf("[drm] §late-pick %a · compose→shown avg %u us (n=%u) · flips %u miss %u · lead %u us (cost hi %u + margin %u) · vblank %u us\n",
                      g_lp_on == 1 ? "on" : "off", g_lp_show_sum / g_lp_show_n, g_lp_show_n,
                      g_lp_flips, g_lp_miss, lp_lead_us(), g_lp_cost_hi, g_lp_margin, lp_vblank_len_us());
        g_lp_show_sum = g_lp_show_n = 0;
    }
}

/* §dual-head — head 2's flips carry this tag as user data (main flips carry 0/1). */
#define HEAD2_FLIP_TAG ((void *)(intptr_t)0x2D2)
static int g_h2_flip_pending;

static void flip_handler(int fd, unsigned int seq, unsigned int s, unsigned int us, void *data)
{
    (void)fd;
    if (data == HEAD2_FLIP_TAG) { g_h2_flip_pending = 0; return; }
    g_front = (int)(intptr_t)data;
    g_flip_pending = 0;

    UINT64 now = (UINT64)s * 1000000ULL + (UINT64)us;
    if (g_vbl_seen && now > g_vbl_us) {
        UINT64   dt   = now - g_vbl_us;
        unsigned dseq = (unsigned)(seq - g_vbl_seq);       /* 래핑 안전 */
        /* ★seq 를 안 올려 주는 드라이버가 있다 — QEMU 가상 디스플레이에서 649/649 가
         * 증분 0 이었다(시각은 정상).  그럴 때만 시각으로 유도한다.  진짜 카운터가
         * 있으면 그쪽이 언제나 우선이다: 유도는 모드 주기가 맞다는 전제를 얹는데,
         * 그 전제 자체가 지금 검증 대상이기 때문이다. */
        if (dseq == 0) {
            UINT64 p = fb_display_period_us();
            dseq = (p && dt > p / 2) ? (unsigned)((dt + p / 2) / p) : 1;
            g_vbl_seq_derived = 1;
        }
        g_vbl_gap = dseq;
        g_vbl_period_sum += dt / dseq;
        g_vbl_period_n++;
        /* 모드에서 «유도한» 주기가 실제와 맞는지 한 번 대조해 둔다.  틀리면 신호
         * 없는 축의 시간 격자 기준값도 같이 틀린 것이다. */
        if (g_vbl_period_n == 120)
            serial_printf("[drm] vblank 실측 주기 = %d us (모드 유도 = %d us, n=120, "
                          "seq=%a)\n",
                          g_vbl_period_sum / g_vbl_period_n, fb_display_period_us(),
                          g_vbl_seq_derived ? "시각에서 유도" : "커널 카운터");
    }
    g_vbl_us  = now;
    g_vbl_seq = seq;
    g_vbl_seen = 1;
    lp_note_done(now);                                     /* §late-pick */
}

static void drain_flip(void)
{
    drmEventContext ev; memset(&ev, 0, sizeof ev);
    ev.version = 2;
    ev.page_flip_handler = flip_handler;
    while (g_flip_pending) {
        struct pollfd pfd = { .fd = drm_fd, .events = POLLIN };
        if (poll(&pfd, 1, 100) <= 0) {                    /* timeout guard */
            /* The flip we submitted never reported completion.  Every frame
             * then pays the full 100 ms here, which is both a 10 fps ceiling
             * AND (because the stall lands inside present_frame's timing) a
             * multiplier on present.c's pending_skip.  Silent before; say it
             * once so "screen holds but frames are skipped" is attributable. */
            if (!g_flip_timeouts++)
                serial_printf("[drm] page-flip event never arrived (100 ms poll "
                              "timeout) -- every frame will stall here; flips "
                              "submitted=%d\n", (UINT64)g_flips);
            break;
        }
        drmHandleEvent(drm_fd, &ev);
    }
}

/* Non-blocking counterpart: consume whatever completion events have already
 * arrived and report whether a flip is still in flight.
 *
 * ★fb_flush must not wait here.  The page-flip contract constrains only the LAST
 * stage — one flip in flight per CRTC — and it says nothing about how often we
 * may compose.  Blocking on it parked the present worker for 93% of a frame: on
 * hardware drain was 15.7 ms of a 16.8 ms frame.  That measurement stands and
 * DESIGN-LINUX-KVM-PIVOT.md §5.4.1 (4번) freezes the conclusion — the rhythm is
 * event-driven, never a blocking wait.
 *
 * ★Two clocks, and this comment used to conflate them.  It said the blocking hurt
 * "because present_tick is paced to the GUEST's vretrace (~70 Hz), while the
 * panel retraces at 60 Hz", and that each composite had to sit on the guest's
 * rate for atomicity (vga_regs.c pinning it).  Neither clause survives: 667c9107
 * cut present_set_vtotal to a no-op, so the host timer is not pinned to the guest
 * at all, and per-frame atomicity comes from the publish double-buffer
 * (guest_present_current, 3afc6425) rather than from the tick rate.  The two
 * numbers belong to different domains — 70 Hz is the emulated CRTC (guest-side
 * contract), 60 Hz is this panel — and only the second one may schedule us.
 *
 * What still holds is the drop rule: the composite lands in fb.backbuf, ordinary
 * RAM that is always available, and only the copy INTO a dumb buffer needs the
 * display to be free.  When it is not, skip the copy — the newest composite stays
 * in backbuf and the next flush takes whatever is freshest then.  A faster source
 * on a slower sink cannot show every frame; the surplus is superseded, not lost,
 * and nothing waits.  §5.4.1 (5번) says the drop should move EARLIER still — a
 * frame nobody asked for should not be composed at all — which is a change to the
 * schedule, not to this function.
 *
 * ★This is also the consumer signal §5.4.1 (2번) wants: the flip-complete event
 * this drains is exactly "the display has taken a frame, send the next one".  It
 * is consumed here and thrown away today. */
static BOOLEAN flip_in_flight(void)
{
    if (!g_flip_pending) return FALSE;

    drmEventContext ev; memset(&ev, 0, sizeof ev);
    ev.version = 2;
    ev.page_flip_handler = flip_handler;

    struct pollfd pfd = { .fd = drm_fd, .events = POLLIN };
    while (g_flip_pending && poll(&pfd, 1, 0) > 0)
        drmHandleEvent(drm_fd, &ev);

    if (!g_flip_pending) return FALSE;

    /* Still pending.  A flip that never completes would silently freeze the
     * display, so keep the old watchdog — it just no longer costs 100 ms a
     * frame to notice. */
    UINT64 now = host_uptime_ms();
    if (!g_flip_wait_since_ms) g_flip_wait_since_ms = now;
    else if (now != (UINT64)-1 && now - g_flip_wait_since_ms > 100 && !g_flip_timeouts++)
        serial_printf("[drm] page-flip event has not arrived in %d ms -- the display "
                      "will hold its last frame; flips submitted=%d\n",
                      (UINT64)(now - g_flip_wait_since_ms), (UINT64)g_flips);
    return TRUE;
}

/* ★위상을 맞출 필요가 없다 — 그러라고 더블 버퍼가 있다.
 *
 * 「vsync 가 있는 곳에서는 blank 구간에만 복사해야 한다」는 맞는 규칙이지만, 그
 * 규칙이 무는 전제는 «스캔아웃 «중인» 버퍼에 쓴다» 이다.  이 경로는 그걸 안 한다:
 * 복사 대상은 정의상 `g_buf[g_front ^ 1]` 이고(fb_flush 참조), 플립이 떠 있으면
 * 복사 자체를 건너뛰며(곧 front 가 될 버퍼도 안 건드린다), `g_front` 는 커널의 완료
 * 콜백에서만 갱신된다.  그리고 drmModePageFlip 은 즉시 반환하고 «다음 vblank 에»
 * 스캔아웃 주소를 바꾸는 것은 CRTC 하드웨어다.
 *
 * ∴ 호스트 타이머 위상이 vsync 대비 얼마나 밀리든, 계속 드리프트하든, 찢김에는
 * 닿지 않는다.  ★그러니 «안전을 위해» vblank 를 폴링(drmWaitVBlank)하거나 플립을
 * 기다리는 코드를 넣지 마라 — 그건 2026-07-22 에 재고 걷어낸 블로킹(프레임의 93%
 * 유휴)을 되부르는 길이고, 사지 못하는 안전을 사는 것이다.  아래 이벤트가 주는 것은
 * 안전이 아니라 **리듬**이다 (그리고 "CRTC 당 in-flight 1개" 제약의 준수).
 *
 * §5.4.1 — this axis HAS a consumer signal, and it is the one this file already
 * asks the kernel for: DRM_MODE_PAGE_FLIP_EVENT.  The completion arrives at the
 * vblank where the flip took effect, which is exactly "the display has taken a
 * frame, send the next one".  The drained event clears flip_in_flight(), and
 * fb_present_sink_state() below turns that into READY / BUSY for the presenter.
 *
 * BUSY is not an error and not a stall: it is the display holding the frame we
 * gave it.  Reporting it lets the presenter skip the compose instead of doing it
 * and discarding the result in the copy stage below. */
present_sink_t fb_present_sink_state(void)
{
    if (!fb.initialized || !g_flip_supported) return PRESENT_SINK_UNKNOWN;
    return flip_in_flight() ? PRESENT_SINK_BUSY : PRESENT_SINK_READY;
}

/* The panel's own period, computed rather than read off vrefresh: that field is
 * rounded to whole Hz (59.94 -> 60), and while the presenter's floor is a
 * rate-limit that cannot accumulate the error, the exact form is free here.
 * clock is in kHz, so htotal*vtotal/(clock*1000) s = htotal*vtotal*1000/clock µs. */
UINT64 fb_display_period_us(void)
{
    if (g_mode.clock && g_mode.htotal && g_mode.vtotal)
        return (UINT64)g_mode.htotal * (UINT64)g_mode.vtotal * 1000ULL
             / (UINT64)g_mode.clock;
    if (g_mode.vrefresh) return 1000000ULL / (UINT64)g_mode.vrefresh;
    return 0;                                  /* present.c owns the fallback */
}

/* Where fb_flush's time actually goes, for the [present] stall report.
 *
 * "flush=30911 us" says the frame was late but not why, and the two candidates
 * want opposite fixes: waiting on the previous flip's vblank is pacing (and may
 * be correct), while time in the copy or the submit is work we are doing.  On
 * hardware the stalls cluster at ~2 vblanks and recur every ~10 frames, which is
 * regular enough that guessing between them has already been wrong once.
 *
 * Microseconds, last flush only; read by present.c when it logs a skip.  The
 * storage lives there (fb.h) — every backend feeds the same trace. */
void fb_flush(void)
{
    if (!fb.initialized) return;

    UINT64 t0 = tsc_rdtsc(), t1, t2;
    fb_flush_drain_us = fb_flush_copy_us = fb_flush_submit_us = 0;
    fb_flush_since_vbl_us = fb_flush_vbl_gap = 0;
    fb_flush_copy_bytes = 0;

    if (drm_gl_active()) {
        /* GPU 경로: present 가 이미 gl_postfx_draw 로 EGL surface 에 다
         * 그렸다.  여기서는 내보내고 flip 만 건다 — backbuffer memcpy 가
         * 아예 없다. */
        if (flip_in_flight()) {                            /* display busy — next tick */
            fb_flush_drain_us = tsc_to_us(tsc_rdtsc() - t0);
            return;
        }
        t1 = tsc_rdtsc();
        fb_flush_drain_us = tsc_to_us(t1 - t0);
        drm_gl_retire();                                   /* 화면에서 내려온 bo 반납 */

        uint32_t fb_id = drm_gl_swap_lock();               /* eglSwapBuffers — 막힐 수 있음 */
        t2 = tsc_rdtsc();
        fb_flush_copy_us = tsc_to_us(t2 - t1);             /* GL 경로에서는 swap 비용 */
        fb_flush_copy_bytes = 0;                           /* ★복사가 없다 — 0 이 그 사실이다 */
        if (!fb_id) return;

        if (g_vbl_seen) { UINT64 n = mono_us();
                          fb_flush_since_vbl_us = (n > g_vbl_us) ? n - g_vbl_us : 0;
                          fb_flush_vbl_gap = g_vbl_gap; }
        lp_note_submit();                                  /* §late-pick */
        if (flip_call(g_crtc_id, fb_id,
                            DRM_MODE_PAGE_FLIP_EVENT,
                            (void *)(intptr_t)g_front) == 0) {
            g_flip_pending = 1;
            g_flip_wait_since_ms = 0;
            g_flip_supported = 1;
            g_flips++;
            if ((g_flips % 60) == 0)
                debug_printf(DBG_CLS_DRM, "[drm-diag] gl page-flips=%d\n", (UINT64)g_flips);
        } else {
            /* flip 거부 — 최소한 화면에는 올린다 (검정으로 멈추는 것보다 낫다).
             * 이 축은 이제 vblank 신호가 없다 (§5.4.1 3번). */
            flip_unsupported_once("gl");
            drmModeSetCrtc(drm_fd, g_crtc_id, fb_id, 0, 0, &g_conn_id, 1, &g_mode);
            drm_gl_retire();
        }
        fb_flush_submit_us = tsc_to_us(tsc_rdtsc() - t2);
        return;
    }

    if (flip_in_flight()) {                                /* display busy — next tick */
        fb_flush_drain_us = tsc_to_us(tsc_rdtsc() - t0);
        return;
    }
    t1 = tsc_rdtsc();
    fb_flush_drain_us = tsc_to_us(t1 - t0);
    int back = g_front ^ 1;

    /* This frame's lines are owed to both buffers; the one we are about to write
     * then settles everything it owes and starts clean. */
    dirty_union(&g_buf_dy0[0], &g_buf_dy1[0], g_dirty_y0, g_dirty_y1);
    dirty_union(&g_buf_dy0[1], &g_buf_dy1[1], g_dirty_y0, g_dirty_y1);
    g_dirty_y0 = g_dirty_y1 = 0;

    UINT32 cy0 = g_buf_dy0[back], cy1 = g_buf_dy1[back];
    if (cy1 > fb.height) cy1 = fb.height;               /* geometry shrank under us */

    /* copy backbuffer → off-screen dumb buffer (respecting its pitch) */
    for (UINT32 y = cy0; y < cy1; y++)
        memcpy(g_buf[back].map + (size_t)y * g_buf[back].pitch,
               fb.backbuf + (size_t)y * fb.width,
               (size_t)fb.width * FRAME_BYTES);

    g_buf_dy0[back] = g_buf_dy1[back] = 0;              /* settled */
    fb_flush_copy_bytes = (UINT64)(cy1 > cy0 ? cy1 - cy0 : 0)
                        * (UINT64)fb.width * FRAME_BYTES;   /* §copy-bytes */

    t2 = tsc_rdtsc();
    fb_flush_copy_us = tsc_to_us(t2 - t1);

    if (g_vbl_seen) { UINT64 n = mono_us();
                      fb_flush_since_vbl_us = (n > g_vbl_us) ? n - g_vbl_us : 0;
                      fb_flush_vbl_gap = g_vbl_gap; }
    lp_note_submit();                                      /* §late-pick */
    if (flip_call(g_crtc_id, g_buf[back].fb_id,
                  DRM_MODE_PAGE_FLIP_EVENT, (void *)(intptr_t)back) == 0) {
        g_flip_pending = 1;
        g_flip_wait_since_ms = 0;
        g_flip_supported = 1;
        g_flips++;
        if ((g_flips % 60) == 0)
            debug_printf(DBG_CLS_DRM, "[drm-diag] page-flips=%d (vsync present working)\n",
                         (UINT64)g_flips);
    } else {
        flip_unsupported_once("dumb");                     /* no completion event on this path */
        g_front = back;                                    /* flip failed — at least it's shown */
    }
    fb_flush_submit_us = tsc_to_us(tsc_rdtsc() - t2);
}

/* One-shot DRM-specific geometry dump — the host-side values that differ per
 * kernel/driver even on the same monitor: the current KMS mode, the dumb-buffer
 * pitch (GPU stride alignment), and which display phase we're in.  Logged from
 * the console `shot` command; the backend-neutral fb.* is dumped by
 * vga_geom_dump (group E core).  All numeric args cast to UINT64. */
void host_display_dump_geometry(const char *when)
{
    const char *dm = (g_disp == DISP_DRM)   ? "DRM"
                   : "NONE";
    char glinfo[96]; drm_gl_describe(glinfo, sizeof glinfo);
    serial_printf("[geom] E-drm %s disp=%s mode=%ux%u@%u conn=%u crtc=%u "
                  "dumb_pitch=%u dumb_size=%u giveup=%u flips=%u\n",
                  when ? when : "", dm,
                  (UINT64)g_mode.hdisplay, (UINT64)g_mode.vdisplay,
                  (UINT64)g_mode.vrefresh, (UINT64)g_conn_id, (UINT64)g_crtc_id,
                  (UINT64)g_buf[0].pitch, (UINT64)g_buf[0].size,
                  (UINT64)g_drm_giveup, (UINT64)g_flips);
    serial_printf("[geom] E-drm   %a\n", glinfo);
}

/* Bare-metal boot-marker surface fb.h exposes — no-op in the DRM backend. */
void boot_marker_hb(void) {}
void boot_marker_isr(void) {}
void boot_marker_alive(void) {}

/* ---- §dual-head head 2 on the GPU (DESIGN-DUAL-HEAD §4.1) ----------------
 *
 * Guest Monitor-2's own output: drm_spare.c lit it (dumb buffer, CPU scaling); once
 * the GPU path is live this takes it over — gl_postfx head 1 with Monitor-2's
 * Settings (stretch, cap, AA, CRT) into a second gbm surface on the same EGL
 * context, page-flipped onto that CRTC.  Runs on the present thread every poke
 * (present.c), under its `presenting` guard, so the context is never in use by the
 * main frame meanwhile.  Its flip events share drm_fd with the main flips and are
 * told apart by HEAD2_FLIP_TAG.  Without the GPU path drm_spare.c keeps it. */
surface_t c1_guest_present_current(void);
void      c1_guest_present_release(void);
UINT32    c1_guest_present_seq(void);

static int g_h2_st;                      /* 0 waiting · 1 handing over · 2 ours · -1 gave up */
static UINT32 g_h2_seq;
/* §mon-follow — head 2's output is about to be given back; it is taken again when drm_spare.c has lit it again. */
static void head2_drop(void)
{
    for (int i = 0; g_h2_flip_pending && i < 10; i++) {
        drmEventContext ev; memset(&ev, 0, sizeof ev);
        ev.version = 2; ev.page_flip_handler = flip_handler;
        struct pollfd p = { .fd = drm_fd, .events = POLLIN };
        if (poll(&p, 1, 10) > 0) drmHandleEvent(drm_fd, &ev);
    }
    g_h2_flip_pending = 0;
    drm_gl_head2_drop();
    if (g_h2_st > 0) g_h2_st = 0;
    g_h2_seq = 0;
}

void host_display_head2_tick(void)
{
    static uint32_t crtc, conn, w2, h2;
    static UINT64 last_pol;
    static drmModeModeInfo mode;
    if (g_h2_st < 0 || !drm_gl_active()) return;
    if (g_h2_st == 0) {
        if (!drm_spare_head2(&crtc, &conn, &mode)) return;
        if (drm_gl_head2_init(mode.hdisplay, mode.vdisplay) != 0) { g_h2_st = -1; return; }
        g_h2_st = 1;
    }
    if (g_h2_st == 1) {
        if (!drm_spare_head2_take()) return;     /* its last CPU frame is not done yet */
        g_h2_st = 2;
    }

    if (g_h2_flip_pending) {                     /* consume whatever completions arrived */
        drmEventContext ev; memset(&ev, 0, sizeof ev);
        ev.version = 2;
        ev.page_flip_handler = flip_handler;
        struct pollfd pfd = { .fd = drm_fd, .events = POLLIN };
        while (g_h2_flip_pending && poll(&pfd, 1, 0) > 0) drmHandleEvent(drm_fd, &ev);
        if (g_h2_flip_pending) return;           /* display still has the last one */
    }

    const setup_cfg_t *cfg = setup_cfg_get();
    const guest_monitor_cfg_t *m = &cfg->mon[CARD_MON_IDX(*cfg, 1)];
    UINT64 pol = (UINT64)m->stretch_mode | (UINT64)m->scale_cap << 8 | (UINT64)m->aa_enabled << 16
               | (UINT64)m->crt_enabled << 24 | (UINT64)m->crt_scanline << 32 | (UINT64)m->crt_mask << 40
               | 1ull << 63;
    UINT32 seq = c1_guest_present_seq();
    if (!seq || (seq == g_h2_seq && pol == last_pol)) return;

    surface_t f = c1_guest_present_current();
    g_h2_seq = seq; last_pol = pol;
    uint32_t fb_id = 0;
    if (f.pixels && f.used.w && f.used.h && drm_gl_head2_bind(&w2, &h2) == 0) {
        gl_postfx_set_policy_head(1, m->stretch_mode, m->scale_cap, m->aa_enabled,
                                  m->crt_enabled, m->crt_scanline, m->crt_mask);
        gl_postfx_draw_head(1, &f, w2, h2);
        drm_gl_head2_retire();                   /* the last flip completed — its predecessor is free */
        fb_id = drm_gl_head2_swap_lock();
        drm_gl_unbind();
    }
    c1_guest_present_release();
    if (!fb_id) return;
    if (drmModePageFlip(drm_fd, crtc, fb_id, DRM_MODE_PAGE_FLIP_EVENT, HEAD2_FLIP_TAG) == 0) {
        g_h2_flip_pending = 1;
    } else {
        drmModeSetCrtc(drm_fd, crtc, fb_id, 0, 0, &conn, 1, &mode);
        drm_gl_head2_retire();
    }
    static int said;
    if (!said++) serial_printf("[drm] head 2 (guest Monitor-2): GPU postfx, crtc %u\n", (UINT64)crtc);
}
