/*
 * osa-glided.c — X2 G5: the Glide pass-through host as a daemon beside another VMM (docs/device/SPEC-GLIDE-PT.md ·
 * DESIGN-PARAVIRT-DEVICES §G5).
 *
 * The same executor our VMM runs (src/guest/glidept/glidept_exec.c + glidept_wnd.c + q3dfx/ · the host library
 * build/glide/libglide2x.so) with a different carrier: a peer of QEMU's ivshmem server protocol
 * (docs/specs/ivshmem-spec.rst — contrib/ivshmem-server or tools/ivshmem-test.py server).  The other VMM
 * (upstream QEMU `-device ivshmem-doorbell`) gives the guest the shared memory as BAR2; the guest wrapper (the same
 * GLIDE2X.DLL · GLIDE3X.DLL · GLIDE.DLL) finds it by the header magic written here and rings BAR0 Doorbell with our
 * peer ID → our eventfd.  Not INLINE: the guest spins on done_seq (SPEC §3).
 *
 * Picture: our own SDL window (a real Voodoo's monitor out — the guest's VGA stays in the VMM's window).  The window
 * is a software surface (no GL of SDL's own): the GL context is the library's, current on this thread.
 * One thread does all: the library wants its calls on the thread that owns the context.
 *
 * OpenGL (SPEC §8 — Mesa GL PT): with 256 MB of shared memory the header says MESA and the OpenGL executor runs too
 * (mesapt_exec.c + mesapt_cntx.c — EGL surfaceless): its mailbox at 0x180 rings vector 1 (our second eventfd), its
 * own thread owns its EGL context (the Glide library's context is the main thread's).  Its frames go to the same
 * window (a Glide picture wins, as in the VMM).  §win (SPEC §9): a program in the desktop's mode draws in its own
 * window in the guest — the frame goes back through 0xC000000 and the guest draws it (GDI), so it shows in the other
 * VMM's window like any program.  The «display mode» is the screen size the guest writes at each register call
 * (`m_screen` — the daemon cannot see the VGA): only a full-screen program opens our window.
 *
 * Usage: osa-glided [-S /tmp/ivshmem_socket] [-s scale]
 *   QEMU:  ivshmem-server -S /tmp/ivshmem_socket -l 256M -n 2   (or tools/ivshmem-test.py server -m 256 -n 2)
 *          qemu-system-i386 … -chardev socket,path=/tmp/ivshmem_socket,id=gp -device ivshmem-doorbell,chardev=gp,vectors=2
 *   (-l 64M -n 1 · vectors=1: Glide only)
 */
#define _GNU_SOURCE
#include "guest/glidept/glidept_exec.h"
#include "guest/glidept/mesapt_exec.h"
#include "guest/glidept/mesapt_trace.h"
#include <pthread.h>
#include <SDL.h>
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define GP_OFF_FIFO    0x0100000u
#define GP_OFF_SHLFB   0x0600000u
#define GP_OFF_MFIFO   0x4000000u
#define GP_OFF_FBTM    0x8000000u
#define GP_MIN_SIZE    (64u << 20)
#define GP_MESA_SIZE   (256u << 20)       /* SPEC §8 — the OpenGL regions reach past 128 MB (a BAR: a power of two) */
#define GP_PROTO       1u
#define GP_FLAG_MESA   2u
#define GP_OFF_WFRAME  0xC000000u        /* SPEC §8 §win — a window's frame, for the guest to draw */
#define GP_WFRAME_MAX  0x2000000u
#define FR_W 1600
#define FR_H 1200

typedef struct {                          /* SPEC §2 — the header page (same as glidept.c) */
    uint32_t magic[2], proto, host_peer, flags, fbram_mb, rsv0[2];
    char     host_id[32];
    uint8_t  rsv1[0x100 - 0x40];
    uint32_t seq, op, reg, val;
    uint32_t ret, done_seq;
    uint8_t  rsv2[0x180 - 0x118];
    uint32_t m_seq, m_op, m_reg, m_val;   /* 0x180 — the OpenGL mailbox (SPEC §8) */
    uint32_t m_ret, m_done_seq;
    uint32_t m_screen, m_client, m_wframe, m_owner;
} gp_hdr_t;
_Static_assert(__builtin_offsetof(gp_hdr_t, m_seq) == 0x180, "SPEC §8");
_Static_assert(__builtin_offsetof(gp_hdr_t, m_owner) == 0x1A4, "SPEC §8");
_Static_assert(__builtin_offsetof(gp_hdr_t, seq) == 0x100, "SPEC §2");
_Static_assert(__builtin_offsetof(gp_hdr_t, done_seq) == 0x114, "SPEC §2");
enum { OP_WRITE_READ = 1, OP_READ = 2 };

/* the executor logs through serial_printf (the VMM's) — here: stderr, a time stamp, %a = %s */
void serial_printf(const char *fmt, ...)
{
    char f[1024];
    size_t j = 0;
    for (size_t i = 0; fmt[i] && j < sizeof f - 2; i++) {
        f[j++] = fmt[i];
        if (fmt[i] == '%' && fmt[i + 1] == 'a') { f[j++] = 's'; i++; }
    }
    f[j] = 0;
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    fprintf(stderr, "%5ld.%03ld ", (long)t.tv_sec % 100000, t.tv_nsec / 1000000);
    va_list ap; va_start(ap, fmt); vfprintf(stderr, f, ap); va_end(ap);
}

static struct {
    int        sock, ev, id;
    volatile int ev_m;                    /* vector 1 — the OpenGL mailbox (-1 = none yet) */
    int        mesa;                      /* 256 MB: OpenGL runs too */
    volatile int m_shown, m_new;
    uint64_t   m_calls, m_swaps;
    uint8_t   *mem;
    size_t     size;
    volatile gp_hdr_t *hdr;
    int      (*read_front)(void *, int, int *, int *);
    int        shown, swap, unread;
    uint32_t  *frame;
    int        fw, fh;
    SDL_Window *win;
    int        scale;
    uint64_t   calls, swaps, shows;
} d = { .sock = -1, .ev = -1, .ev_m = -1, .id = -1, .scale = 1 };

static uint64_t now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000; }

/* ---- the server protocol: an int64 and maybe one fd per message ---------------------------------------------- */
static int recv_msg(int64_t *num, int *fd)
{
    char cbuf[CMSG_SPACE(sizeof(int))];
    struct iovec io = { .iov_base = num, .iov_len = sizeof *num };
    struct msghdr m = { .msg_iov = &io, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof cbuf };
    *fd = -1;
    ssize_t n = recvmsg(d.sock, &m, 0);
    if (n != sizeof *num) return -1;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) memcpy(fd, CMSG_DATA(c), sizeof(int));
    return 0;
}

static void write_header(void)
{
    d.hdr = (volatile gp_hdr_t *)d.mem;
    d.hdr->proto = GP_PROTO;
    d.hdr->host_peer = (uint32_t)d.id;
    d.hdr->flags = d.mesa ? GP_FLAG_MESA : 0;             /* not INLINE: the guest spins on done_seq */
    d.hdr->fbram_mb = (uint32_t)glidept_wnd_fbram();
    snprintf((char *)d.hdr->host_id, sizeof d.hdr->host_id, "osa-glided");
    d.hdr->done_seq = d.hdr->seq;                         /* a guest from before us: nothing pending */
    d.hdr->m_done_seq = d.hdr->m_seq;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    d.hdr->magic[0] = 0x4741534Fu;                        /* "OSAG" — last: the guest takes the device from here */
    d.hdr->magic[1] = 0x4544494Cu;                        /* "LIDE" */
}

/* one message after the greeting: a peer's eventfd · a peer gone · our own eventfd (the first one = vector 0) */
static int server_msg(void)
{
    int64_t num; int fd;
    if (recv_msg(&num, &fd) < 0) return -1;
    if (num == d.id && fd >= 0) {
        if (d.ev < 0) { d.ev = fd; serial_printf("[glided] doorbell vector 0 = eventfd %d\n", fd); }
        else if (d.ev_m < 0 && d.mesa) { __atomic_store_n(&d.ev_m, fd, __ATOMIC_RELEASE); serial_printf("[glided] doorbell vector 1 (OpenGL) = eventfd %d\n", fd); }
        else close(fd);                                   /* more vectors: we use 0 · 1 only */
    } else if (fd >= 0) close(fd);                        /* a peer's vector — we never ring anyone */
    else if (num >= 0) {
        serial_printf("[glided] peer %ld left\n", (long)num);
        /* the guest is gone (the VMM quit): its OpenGL owner's PID with it — a 9x PID could name a live process of the
         * next boot (glidept.c frees it at a soft reset · a QEMU reset is not seen here) */
        if (d.hdr && d.hdr->m_owner) { serial_printf("[glided] the OpenGL owner %x freed\n", d.hdr->m_owner); d.hdr->m_owner = 0; }
    }
    return 0;
}

static int server_connect(const char *path)
{
    d.sock = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
    if (d.sock < 0 || connect(d.sock, (struct sockaddr *)&a, sizeof a) < 0) {
        serial_printf("[glided] ★cannot connect to the ivshmem server %s (%s)\n", path, strerror(errno));
        return -1;
    }
    int64_t num; int fd;
    if (recv_msg(&num, &fd) < 0 || num != 0) { serial_printf("[glided] ★server protocol is not 0\n"); return -1; }
    if (recv_msg(&num, &fd) < 0 || num < 0 || num > 0xFFFF) { serial_printf("[glided] ★no peer ID\n"); return -1; }
    d.id = (int)num;
    if (recv_msg(&num, &fd) < 0 || num != -1 || fd < 0) { serial_printf("[glided] ★no shared memory\n"); return -1; }
    struct stat st;
    if (fstat(fd, &st) < 0 || (size_t)st.st_size < GP_MIN_SIZE) {
        serial_printf("[glided] ★shared memory is %ld bytes — the Glide layout needs 64 MB (server -l 64M)\n", (long)st.st_size);
        return -1;
    }
    d.size = (size_t)st.st_size;
    d.mem = mmap(NULL, d.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (d.mem == MAP_FAILED) { serial_printf("[glided] ★mmap: %s\n", strerror(errno)); return -1; }
    serial_printf("[glided] server %s · peer ID %d · shared memory %zu MB\n", path, d.id, d.size >> 20);
    return 0;
}

/* ---- the library (as glidept.c) ------------------------------------------------------------------------------ */
static void *load_lib(void)
{
    char exe[PATH_MAX], path[PATH_MAX + 64];
    const char *env = getenv("OSA_GLIDE_LIB");
    void *h = NULL;
    if (env && *env && (h = dlopen(env, RTLD_NOW | RTLD_GLOBAL))) return h;
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n > 0) {
        exe[n] = 0;
        char *s = strrchr(exe, '/'); if (s) *s = 0;
        snprintf(path, sizeof path, "%s/glide/libglide2x.so", exe);
        if ((h = dlopen(path, RTLD_NOW | RTLD_GLOBAL))) return h;
        snprintf(path, sizeof path, "%s/../build/glide/libglide2x.so", exe);
        if ((h = dlopen(path, RTLD_NOW | RTLD_GLOBAL))) return h;
    }
    if (!(h = dlopen("libglide2x.so", RTLD_NOW | RTLD_GLOBAL)))
        serial_printf("[glided] ★no host Glide library (%s)\n", dlerror());
    return h;
}

static int prepare_dir(void)
{
    static char dir[PATH_MAX];
    const char *base = getenv("TMPDIR");
    snprintf(dir, sizeof dir, "%s/osa-glided-%d", base && *base ? base : "/tmp", (int)getpid());
    if (mkdir(dir, 0700) < 0 && errno != EEXIST) return 0;
    setenv("OPENGLIDE_DIR", dir, 1);
    char ini[PATH_MAX + 32];
    snprintf(ini, sizeof ini, "%s/OpenGLid.ini", dir);
    FILE *fp = fopen(ini, "w");
    if (!fp) return 0;
    fprintf(fp, "Version=0.09rc9\n\n[Options]\nFrameBufferMemorySize=%d\nNoSplash=1\n", glidept_wnd_fbram());
    fclose(fp);
    return 1;
}

/* ---- the picture --------------------------------------------------------------------------------------------- */
static void on_shown(int on)
{
    if (d.shown != on) serial_printf("[glided] picture %s\n", on ? "on" : "off");
    d.shown = on;
    if (on) d.shows++;
    if (!on && d.win) {                                   /* the card lets the monitor go: black */
        SDL_Surface *s = SDL_GetWindowSurface(d.win);
        if (s) { SDL_FillRect(s, NULL, 0); SDL_UpdateWindowSurface(d.win); }
    }
}
static void on_swapped(void) { d.swap = 1; }
static const glidept_wnd_ops_t k_ops = { .shown = on_shown, .swapped = on_swapped };

static void show_frame(const uint32_t *px, int w, int h);
static void present(void)
{
    int w = 0, h = 0;
    if (!d.read_front || !d.read_front(NULL, 0, &w, &h) || w <= 0 || h <= 0 || w > FR_W || h > FR_H) return;
    d.read_front(d.frame, FR_W * 4, &w, &h);
    d.unread = 0;
    show_frame(d.frame, w, h);
}
/* SPEC §8 — the OpenGL context's newest frame (taking it lets the next swap read out again) */
static void present_mesa(void)
{
    int w = 0, h = 0;
    __atomic_store_n(&d.m_new, 0, __ATOMIC_RELAXED);
    if (!mesapt_cntx_read_front(d.frame, FR_W, FR_W, FR_H, &w, &h) || w <= 0 || h <= 0) return;
    show_frame(d.frame, w, h);       /* full screen only — a window is the guest's to draw (§win) */
}
static void show_frame(const uint32_t *px, int w, int h)
{
    if (!d.win) {
        d.win = SDL_CreateWindow("OS Adapter 3D", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
                                 w * d.scale, h * d.scale, 0);
        if (!d.win) { serial_printf("[glided] ★window: %s\n", SDL_GetError()); return; }
    }
    int ww, wh; SDL_GetWindowSize(d.win, &ww, &wh);
    if (ww != w * d.scale || wh != h * d.scale) SDL_SetWindowSize(d.win, w * d.scale, h * d.scale);
    if (w != d.fw || h != d.fh) { d.fw = w; d.fh = h; serial_printf("[glided] %dx%d\n", w, h); }
    SDL_Surface *src = SDL_CreateRGBSurfaceWithFormatFrom((void *)px, w, h, 32, FR_W * 4, SDL_PIXELFORMAT_XRGB8888);
    SDL_Surface *dst = SDL_GetWindowSurface(d.win);
    if (src && dst) {
        if (d.scale == 1) SDL_BlitSurface(src, NULL, dst, NULL);
        else SDL_BlitScaled(src, NULL, dst, NULL);
        SDL_UpdateWindowSurface(d.win);
    }
    if (src) SDL_FreeSurface(src);
}

/* ---- the mailbox (SPEC §3) ----------------------------------------------------------------------------------- */
static void mailbox(void)
{
    volatile gp_hdr_t *h = d.hdr;
    uint32_t seq = h->seq;
    if (seq == h->done_seq) return;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    uint32_t op = h->op, reg = h->reg, v = h->val, r = 0;
    if ((op == OP_WRITE_READ || op == OP_READ) && (reg == 0xFC0 || reg == 0xFBC || reg == 0xFB8 || reg == 0xFB0)) {
        if (op == OP_WRITE_READ) glidept_write(reg, v);
        r = glidept_read(reg);
        d.calls++;
        if (d.swap) { d.swap = 0; d.swaps++; d.unread = 1; }
    }
    h->ret = r;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    h->done_seq = seq;
}

/* ---- OpenGL (SPEC §8) — its own thread: it owns the EGL context ------------------------------------------- */
static void m_on_shown(int on)
{
    if (__atomic_exchange_n(&d.m_shown, on, __ATOMIC_ACQ_REL) != on) serial_printf("[glided] OpenGL picture %s\n", on ? "on" : "off");
}
static void m_on_swapped(void) { d.m_swaps++; __atomic_store_n(&d.m_new, 1, __ATOMIC_RELEASE); }
static void m_screen(int *w, int *h) { uint32_t v = d.hdr->m_screen; *w = (int)(v & 0xFFFF); *h = (int)(v >> 16); }
/* SPEC §9 — the guest's display mode as this host knows it: the screen size the guest wrote (it writes it before every
 * register call, the DLL load included) — a program that changed it is full screen */
static uint64_t m_vga_mode(void) { return d.hdr->m_screen; }
static void m_client(int *w, int *h) { uint32_t v = d.hdr->m_client; *w = (int)(v & 0xFFFF); *h = (int)((v >> 16) & 0x7FFF); }
static uint8_t *m_wframe(size_t *cap) { *cap = GP_WFRAME_MAX; return d.mem + GP_OFF_WFRAME; }
static void m_wframe_ready(int w, int h) { d.hdr->m_wframe = ((uint32_t)h << 16) | ((uint32_t)w & 0xFFFF); }
static const mesapt_cntx_ops_t k_mops = { .shown = m_on_shown, .swapped = m_on_swapped, .screen = m_screen,
                                          .vga_mode = m_vga_mode, .client = m_client, .wframe = m_wframe,
                                          .wframe_ready = m_wframe_ready };

static void mailbox_mesa(void)
{
    volatile gp_hdr_t *h = d.hdr;
    uint32_t seq = h->m_seq;
    if (seq == h->m_done_seq) return;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    uint32_t op = h->m_op, reg = h->m_reg, v = h->m_val, r = 0;
    if ((op == OP_WRITE_READ || op == OP_READ) && reg < 0x1000 && !(reg & 3)) {
        const uint64_t j0 = g_mtrace ? mtrace_ns() : 0;
        if (op == OP_WRITE_READ) mesapt_write(reg, v);
        r = mesapt_read(reg);
        d.m_calls++;
        if (g_mtrace) mtrace_job(mtrace_ns() - j0, reg == 0xFC0 ? v : 0x10000u | reg, d.m_swaps);
    }
    h->m_ret = r;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    h->m_done_seq = seq;
}

static void *mesa_main(void *arg)
{
    (void)arg;
    pthread_setname_np(pthread_self(), "osa-mesa");
    mtrace_open();
    for (;;) {
        int ev = __atomic_load_n(&d.ev_m, __ATOMIC_ACQUIRE);
        /* the eventfd wakes us; the timeout runs the display timers while the guest is quiet (and covers a ring
         * before the eventfd came) */
        struct pollfd p = { .fd = ev, .events = POLLIN };
        int n = poll(&p, ev >= 0 ? 1 : 0, ev >= 0 ? 100 : 10);
        if (n > 0 && (p.revents & POLLIN)) { uint64_t x; if (read(ev, &x, sizeof x) < 0) { } }
        mailbox_mesa();
        mesapt_exec_tick(); mesapt_cntx_tick();
        if (!n && g_mtrace) fflush(g_mtrace);
    }
    return NULL;
}

static volatile sig_atomic_t quit;
static void on_sig(int s) { (void)s; quit = 1; }

int main(int argc, char **argv)
{
    const char *path = "/tmp/ivshmem_socket";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-S") && i + 1 < argc) path = argv[++i];
        else if (!strcmp(argv[i], "-s") && i + 1 < argc) d.scale = atoi(argv[++i]) > 0 ? atoi(argv[i]) : 1;
        else { fprintf(stderr, "usage: %s [-S ivshmem-server socket] [-s window scale]\n", argv[0]); return 2; }
    }
    signal(SIGINT, on_sig); signal(SIGTERM, on_sig); signal(SIGPIPE, SIG_IGN);
    if (!(d.frame = malloc((size_t)FR_W * FR_H * 4))) return 1;
    void *lib = prepare_dir() ? load_lib() : NULL;
    if (!lib) return 1;
    d.read_front = (int (*)(void *, int, int *, int *))dlsym(lib, "osaGlideReadFront");
    SDL_SetHint(SDL_HINT_FRAMEBUFFER_ACCELERATION, "0");  /* no GL of SDL's own — the library's context stays current */
    if (SDL_Init(SDL_INIT_VIDEO) < 0) { serial_printf("[glided] ★SDL: %s\n", SDL_GetError()); return 1; }
    if (server_connect(path) < 0) return 1;
    glidept_exec_attach(d.mem + GP_OFF_FIFO, d.mem + GP_OFF_SHLFB);
    glidept_wnd_set_ops(&k_ops);
    d.mesa = d.size >= GP_MESA_SIZE;
    if (d.mesa) {
        pthread_t t;
        mesapt_exec_attach(d.mem + GP_OFF_MFIFO, d.mem + GP_OFF_FBTM);
        mesapt_cntx_set_ops(&k_mops);
        if (pthread_create(&t, NULL, mesa_main, NULL)) { serial_printf("[glided] ★cannot start the OpenGL thread\n"); d.mesa = 0; }
    }
    write_header();
    serial_printf("[glided] Glide%s pass-through · proto %u · fbRam %d MB · waiting for the guest\n",
                  d.mesa ? " + OpenGL" : "", GP_PROTO, glidept_wnd_fbram());
    if (!d.mesa) serial_printf("[glided] OpenGL off — it needs 256 MB of shared memory (server -l 256M) and 2 vectors\n");

    uint64_t last_show = 0, t0 = now_ms(), s0 = 0, c0 = 0, ms0 = 0, mc0 = 0;
    while (!quit) {
        struct pollfd p[2] = { { .fd = d.sock, .events = POLLIN }, { .fd = d.ev, .events = POLLIN } };
        /* the guest spins on done_seq while a call is out: the eventfd wakes us; the short timeout covers a ring
         * that came before the eventfd was ours and keeps the window alive */
        int n = poll(p, d.ev >= 0 ? 2 : 1, (d.shown || d.m_shown) ? 4 : 20);
        if (n < 0 && errno != EINTR) break;
        if (n > 0 && (p[0].revents & (POLLIN | POLLHUP | POLLERR))) {
            if (server_msg() < 0) { serial_printf("[glided] server closed the connection\n"); break; }
        }
        if (n > 0 && d.ev >= 0 && (p[1].revents & POLLIN)) { uint64_t x; if (read(d.ev, &x, sizeof x) < 0) { } }
        mailbox();
        SDL_Event e;
        while (SDL_PollEvent(&e)) if (e.type == SDL_QUIT) quit = 1;
        uint64_t now = now_ms();
        if (d.shown && d.unread && now - last_show >= 16) { present(); last_show = now; }
        else if (!d.shown && __atomic_load_n(&d.m_shown, __ATOMIC_ACQUIRE) && __atomic_load_n(&d.m_new, __ATOMIC_ACQUIRE)
                 && now - last_show >= 16) { present_mesa(); last_show = now; }
        if (now - t0 >= 5000) {
            if (d.swaps != s0) serial_printf("[glided] %lu swaps/s · %lu calls/s\n",
                                             (unsigned long)((d.swaps - s0) * 1000 / (now - t0)),
                                             (unsigned long)((d.calls - c0) * 1000 / (now - t0)));
            if (d.m_swaps != ms0) serial_printf("[glided] OpenGL %lu swaps/s · %lu calls/s\n",
                                                (unsigned long)((d.m_swaps - ms0) * 1000 / (now - t0)),
                                                (unsigned long)((d.m_calls - mc0) * 1000 / (now - t0)));
            t0 = now; s0 = d.swaps; c0 = d.calls; ms0 = d.m_swaps; mc0 = d.m_calls;
        }
    }
    serial_printf("[glided] exit\n");
    SDL_Quit();
    return 0;
}
