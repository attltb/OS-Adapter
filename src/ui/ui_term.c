/* ui/ui_term.c — see ui_term.h.  A shell on a pseudo-terminal, an xterm subset (what busybox vi · less · top and
 * coloured output use), and the box it is drawn in. */
#ifndef _WIN32
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pty.h>
#include <sched.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ui/ui_term.h"

#ifdef _WIN32       /* the Manager on Windows: never offered */
BOOLEAN ui_term_offered(void) { return FALSE; }
BOOLEAN ui_term_is_open(void) { return FALSE; }
BOOLEAN ui_term_open(UINT32 w, UINT32 h, UINT32 k, char *err, UINTN cap) { (void)w; (void)h; (void)k; if (cap) err[0] = 0; return FALSE; }
void    ui_term_key(UINT16 key, BOOLEAN down, char ch, UINT8 mods) { (void)key; (void)down; (void)ch; (void)mods; }
void    ui_term_wheel(INT8 delta) { (void)delta; }
BOOLEAN ui_term_pointer(INT32 x, INT32 y) { (void)x; (void)y; return FALSE; }
void    ui_term_press(INT32 x, INT32 y) { (void)x; (void)y; }
BOOLEAN ui_term_release(INT32 x, INT32 y) { (void)x; (void)y; return FALSE; }
BOOLEAN ui_term_tick(void) { return FALSE; }
void    ui_term_draw(surface_t *s, BOOLEAN always) { (void)s; (void)always; }
#else

#include "driver/hotkey.h"
#include "driver/kbd_dev.h"
#include "tools/serial.h"
#include "ui/ui_draw.h"
#include "ui/ui_gfx.h"

#define COLS_MAX  132
#define ROWS_MAX  50
#define HIST      2000          /* scrollback lines */
#define TITLE     "Terminal"

enum { F_BOLD = 1, F_UNDER = 2, F_REV = 4, F_TAIL = 8 /* right half of a wide character */ };
#define C_DEF 0x02000000u       /* the default colour · else 0..255 = palette, C_RGB | rgb */
#define C_RGB 0x01000000u

typedef struct { UINT32 cp, fg, bg; UINT8 fl; } cell_t;
typedef struct { int x, y; UINT32 fg, bg; UINT8 fl; BOOLEAN g0line; } save_t;

static struct {
    BOOLEAN open, dirty, hot;                  /* hot = the pointer is on the close button */
    int     fd;
    pid_t   pid;
    UINT16  swallow;                           /* the key that opened it, until it is let go */
    BOOLEAN caps;
    /* the box */
    INT32   x, y, w, h, bar, k;                /* bar = title bar height */
    INT32   sw, sh;                            /* the screen's size */
    BOOLEAN held; INT32 hx, hy;                /* the title bar is held, at this place in the box */
    /* the screen */
    int     cols, rows;
    cell_t *main, *alt, *scr;                  /* scr = the one shown */
    cell_t *hist;                              /* HIST × cols, a ring */
    int     hhead, hn, view;                   /* next slot · lines kept · lines scrolled back */
    save_t  c, saved;                          /* the cursor and its attributes */
    int     top, bot;                          /* scroll region, inclusive */
    BOOLEAN wrap_next, autowrap, cur_on, appcur;
    /* the parser */
    enum { S_TEXT, S_ESC, S_CSI, S_STR, S_STR_ESC, S_CHARSET, S_HASH } st;
    int     par[16], npar;
    char    pfx, csinter;                      /* ? > = after CSI · an intermediate byte */
    BOOLEAN g0sel;
    UINT32  u8; int u8n;                       /* UTF-8 being put together */
    UINT32  last;                              /* for REP */
} t = { .fd = -1 };

static pid_t g_gone[8];                        /* closed, not reaped yet */

BOOLEAN ui_term_offered(void)
{
    const char *a = getenv("OSA_APPLIANCE"), *r = getenv("OSA_REMOTE");
    return a && *a == '1' && !(r && atoi(r) > 0);
}
BOOLEAN ui_term_is_open(void) { return t.open; }

/* ---- the screen ----------------------------------------------------------- */

static cell_t *row(int y) { return t.scr + y * t.cols; }

static void blank(cell_t *c, int n)
{
    for (int i = 0; i < n; i++) c[i] = (cell_t){ ' ', C_DEF, t.c.bg, 0 };
}

static void scroll_up(int top, int bot, int n)
{
    if (n > bot - top + 1) n = bot - top + 1;
    if (n <= 0) return;
    if (top == 0 && t.scr == t.main)
        for (int i = 0; i < n; i++) {
            memcpy(t.hist + t.hhead * t.cols, row(i), sizeof(cell_t) * (size_t)t.cols);
            t.hhead = (t.hhead + 1) % HIST;
            if (t.hn < HIST) t.hn++;
            if (t.view && t.view < t.hn) t.view++;         /* what is being read stays put */
        }
    memmove(row(top), row(top + n), sizeof(cell_t) * (size_t)(t.cols * (bot - top + 1 - n)));
    blank(row(bot + 1 - n), n * t.cols);
}

static void scroll_down(int top, int bot, int n)
{
    if (n > bot - top + 1) n = bot - top + 1;
    if (n <= 0) return;
    memmove(row(top + n), row(top), sizeof(cell_t) * (size_t)(t.cols * (bot - top + 1 - n)));
    blank(row(top), n * t.cols);
}

static void line_feed(void)
{
    if (t.c.y == t.bot) scroll_up(t.top, t.bot, 1);
    else if (t.c.y < t.rows - 1) t.c.y++;
}

static void move_to(int x, int y)
{
    t.c.x = x < 0 ? 0 : x >= t.cols ? t.cols - 1 : x;
    t.c.y = y < 0 ? 0 : y >= t.rows ? t.rows - 1 : y;
    t.wrap_next = FALSE;
}

static void put_cp(UINT32 cp)
{
    static const UINT16 line[32] = {           /* DEC line drawing, ` … DEL */
        0x25C6, 0x2592, 0x2409, 0x240C, 0x240D, 0x240A, 0xB0, 0xB1, 0x2424, 0x240B, 0x2518, 0x2510, 0x250C, 0x2514, 0x253C, 0x23BA,
        0x23BB, 0x2500, 0x23BC, 0x23BD, 0x251C, 0x2524, 0x2534, 0x252C, 0x2502, 0x2264, 0x2265, 0x3C0, 0x2260, 0xA3, 0xB7, ' ' };
    if (t.c.g0line && cp >= 0x60 && cp < 0x80) cp = line[cp - 0x60];
    if (ui_cp_is_combining(cp)) return;        /* a cell holds one code point */
    int w = (int)ui_cp_cells(cp);
    if (w < 1) return;
    if (t.wrap_next || t.c.x + w > t.cols) {
        if (t.autowrap) { t.c.x = 0; line_feed(); }
        else t.c.x = t.cols - w;
        t.wrap_next = FALSE;
    }
    cell_t *r = row(t.c.y), *c = r + t.c.x;
    if ((c->fl & F_TAIL) && t.c.x > 0) c[-1].cp = ' ';     /* half of a wide one goes: so does the other half */
    if (t.c.x + w < t.cols && (c[w].fl & F_TAIL)) { c[w].cp = ' '; c[w].fl &= (UINT8)~F_TAIL; }
    *c = (cell_t){ cp, t.c.fg, t.c.bg, t.c.fl };
    if (w == 2) c[1] = (cell_t){ ' ', t.c.fg, t.c.bg, (UINT8)(t.c.fl | F_TAIL) };
    t.last = cp;
    if (t.c.x + w >= t.cols) { t.c.x = t.cols - 1; t.wrap_next = TRUE; }
    else t.c.x += w;
}

static void reset_screen(void)
{
    t.scr = t.main;
    t.c = t.saved = (save_t){ 0, 0, C_DEF, C_DEF, 0, FALSE };
    t.top = 0; t.bot = t.rows - 1;
    t.wrap_next = FALSE; t.autowrap = TRUE; t.cur_on = TRUE; t.appcur = FALSE;
    blank(t.main, t.rows * t.cols);
    blank(t.alt, t.rows * t.cols);
}

/* ---- escape sequences ------------------------------------------------------ */

static void send(const char *b, size_t n)
{
    while (n) {
        ssize_t r = write(t.fd, b, n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return;                    /* full: nobody reads it */
        b += r; n -= (size_t)r;
    }
}

static void sgr(void)
{
    for (int i = 0; i < t.npar || i == 0; i++) {
        int p = t.par[i];
        if (p == 0) { t.c.fg = t.c.bg = C_DEF; t.c.fl = 0; }
        else if (p == 1) t.c.fl |= F_BOLD;
        else if (p == 4) t.c.fl |= F_UNDER;
        else if (p == 7) t.c.fl |= F_REV;
        else if (p == 22) t.c.fl &= (UINT8)~F_BOLD;
        else if (p == 24) t.c.fl &= (UINT8)~F_UNDER;
        else if (p == 27) t.c.fl &= (UINT8)~F_REV;
        else if (p >= 30 && p <= 37) t.c.fg = (UINT32)(p - 30);
        else if (p >= 40 && p <= 47) t.c.bg = (UINT32)(p - 40);
        else if (p >= 90 && p <= 97) t.c.fg = (UINT32)(p - 90 + 8);
        else if (p >= 100 && p <= 107) t.c.bg = (UINT32)(p - 100 + 8);
        else if (p == 39) t.c.fg = C_DEF;
        else if (p == 49) t.c.bg = C_DEF;
        else if (p == 38 || p == 48) {
            UINT32 col;
            if (i + 2 < t.npar && t.par[i + 1] == 5) { col = (UINT32)t.par[i + 2] & 0xFF; i += 2; }
            else if (i + 4 < t.npar && t.par[i + 1] == 2) {
                col = C_RGB | ((UINT32)t.par[i + 2] & 0xFF) << 16 | ((UINT32)t.par[i + 3] & 0xFF) << 8 | ((UINT32)t.par[i + 4] & 0xFF);
                i += 4;
            } else return;
            if (p == 38) t.c.fg = col; else t.c.bg = col;
        }
    }
}

static void mode_set(int p, BOOLEAN on)
{
    if (t.pfx != '?') return;
    switch (p) {
    case 1:  t.appcur = on; break;
    case 7:  t.autowrap = on; break;
    case 25: t.cur_on = on; break;
    case 47: case 1047: case 1049:
        if (on == (t.scr == t.alt)) break;
        if (on) { if (p == 1049) t.saved = t.c; t.scr = t.alt; blank(t.alt, t.rows * t.cols); }
        else    { t.scr = t.main; if (p == 1049) t.c = t.saved; }
        t.wrap_next = FALSE; t.view = 0;
        break;
    default: break;
    }
}

static void csi(char f)
{
    const int p0 = t.par[0], n = p0 > 0 ? p0 : 1, x = t.c.x, y = t.c.y;
    char b[32];
    if (t.csinter) return;
    if (t.pfx && f != 'h' && f != 'l') return;             /* private ones we do not have */
    switch (f) {
    case 'A': move_to(x, y >= t.top && y - n < t.top ? t.top : y - n); break;
    case 'B': case 'e': move_to(x, y <= t.bot && y + n > t.bot ? t.bot : y + n); break;
    case 'C': case 'a': move_to(x + n, y); break;
    case 'D': move_to(x - n, y); break;
    case 'E': move_to(0, y + n); break;
    case 'F': move_to(0, y - n); break;
    case 'G': case '`': move_to(n - 1, y); break;
    case 'd': move_to(x, n - 1); break;
    case 'H': case 'f': move_to((t.npar > 1 && t.par[1] > 0 ? t.par[1] : 1) - 1, n - 1); break;
    case 'J':
        if (p0 == 0) { blank(row(y) + x, t.cols - x); if (y + 1 < t.rows) blank(row(y + 1), (t.rows - y - 1) * t.cols); }
        else if (p0 == 1) blank(t.scr, y * t.cols + x + 1);
        else if (p0 == 2) blank(t.scr, t.rows * t.cols);
        else if (p0 == 3) t.hn = t.hhead = t.view = 0;
        t.wrap_next = FALSE;
        break;
    case 'K':
        if (p0 == 0) blank(row(y) + x, t.cols - x);
        else if (p0 == 1) blank(row(y), x + 1);
        else if (p0 == 2) blank(row(y), t.cols);
        t.wrap_next = FALSE;
        break;
    case 'L': if (y >= t.top && y <= t.bot) scroll_down(y, t.bot, n); break;
    case 'M':
        if (y >= t.top && y <= t.bot) {        /* not into the scrollback: these lines are deleted */
            cell_t *keep = t.main;
            if (y == 0) t.main = NULL;
            scroll_up(y, t.bot, n);
            t.main = keep;
        }
        break;
    case 'S': scroll_up(t.top, t.bot, n); break;
    case 'T': scroll_down(t.top, t.bot, n); break;
    case 'P': case '@': case 'X': {
        cell_t *r = row(y) + x;
        const int room = t.cols - x, m = n < room ? n : room;
        if (f == 'P') { memmove(r, r + m, sizeof *r * (size_t)(room - m)); blank(r + room - m, m); }
        else { if (f == '@') memmove(r + m, r, sizeof *r * (size_t)(room - m)); blank(r, m); }
        t.wrap_next = FALSE;
        break;
    }
    case 'b': if (t.last) for (int i = 0; i < n && i < t.cols * t.rows; i++) put_cp(t.last); break;
    case 'm': sgr(); break;
    case 'r': {
        const int a = n - 1, e = t.npar > 1 && t.par[1] > 0 ? t.par[1] - 1 : t.rows - 1;
        t.top = 0; t.bot = t.rows - 1;
        if (a < e && e < t.rows) { t.top = a; t.bot = e; }
        move_to(0, 0);
        break;
    }
    case 's': t.saved = t.c; break;
    case 'u': t.c = t.saved; t.wrap_next = FALSE; break;
    case 'h': case 'l': for (int i = 0; i < t.npar; i++) mode_set(t.par[i], f == 'h'); break;
    case 'n':                                  /* busybox asks where the cursor is */
        if (p0 == 6) { int l = snprintf(b, sizeof b, "\033[%d;%dR", y + 1, x + 1); send(b, (size_t)l); }
        else if (p0 == 5) send("\033[0n", 4);
        break;
    case 'c': send("\033[?6c", 5); break;
    default: break;
    }
}

static void control(UINT8 c)
{
    switch (c) {
    case 0x08: if (t.c.x) t.c.x--; t.wrap_next = FALSE; break;
    case 0x09: move_to((t.c.x | 7) + 1, t.c.y); break;
    case 0x0A: case 0x0B: case 0x0C: line_feed(); t.wrap_next = FALSE; break;
    case 0x0D: t.c.x = 0; t.wrap_next = FALSE; break;
    default: break;
    }
}

static void feed(UINT8 c)
{
    if (t.st == S_STR) {                       /* a window title and the like: thrown away */
        if (c == 0x07 || c == 0x18) t.st = S_TEXT;
        else if (c == 0x1B) t.st = S_STR_ESC;
        return;
    }
    if (c == 0x18 || c == 0x1A) { t.st = S_TEXT; return; }
    if (c == 0x1B) { t.st = t.st == S_STR_ESC ? S_STR_ESC : S_ESC; t.u8n = 0; return; }
    if (c < 0x20) { t.u8n = 0; if (t.st == S_STR_ESC) t.st = S_STR; else control(c); return; }
    switch (t.st) {
    case S_TEXT:
        if (c < 0x80) { t.u8n = 0; if (c != 0x7F || t.c.g0line) put_cp(c); }
        else if (c < 0xC0) { if (t.u8n) { t.u8 = t.u8 << 6 | (c & 0x3F); if (!--t.u8n) put_cp(t.u8 >= 0xA0 && t.u8 < 0x110000 ? t.u8 : 0xFFFD); } }
        else if (c < 0xE0) { t.u8 = c & 0x1F; t.u8n = 1; }
        else if (c < 0xF0) { t.u8 = c & 0x0F; t.u8n = 2; }
        else               { t.u8 = c & 0x07; t.u8n = 3; }
        return;
    case S_STR_ESC: t.st = c == '\\' ? S_TEXT : S_STR; return;
    case S_CHARSET: if (t.g0sel) t.c.g0line = c == '0'; t.st = S_TEXT; return;
    case S_HASH: t.st = S_TEXT; return;
    case S_ESC:
        t.st = S_TEXT;
        switch (c) {
        case '[': t.st = S_CSI; memset(t.par, 0, sizeof t.par); t.npar = 0; t.pfx = t.csinter = 0; break;
        case ']': case 'P': case 'X': case '^': case '_': t.st = S_STR; break;
        case '(': case ')': case '*': case '+': t.st = S_CHARSET; t.g0sel = c == '('; break;
        case '#': case '%': case ' ': t.st = S_HASH; break;
        case '7': t.saved = t.c; break;
        case '8': t.c = t.saved; t.wrap_next = FALSE; break;
        case 'D': line_feed(); break;
        case 'E': t.c.x = 0; line_feed(); break;
        case 'M': if (t.c.y == t.top) scroll_down(t.top, t.bot, 1); else if (t.c.y) t.c.y--; break;
        case 'c': reset_screen(); break;
        default: break;
        }
        return;
    case S_CSI:
        if (c >= '0' && c <= '9') {
            if (!t.npar) t.npar = 1;
            int *p = &t.par[t.npar - 1];
            if (*p < 10000) *p = *p * 10 + (c - '0');
        } else if (c == ';' || c == ':') {
            if (!t.npar) t.npar = 1;
            if (t.npar < 16) t.npar++;
        } else if (c >= '<' && c <= '?') t.pfx = (char)c;
        else if (c < 0x30) t.csinter = (char)c;
        else { t.st = S_TEXT; if (c >= 0x40 && c < 0x7F) csi((char)c); }
        return;
    default: t.st = S_TEXT; return;
    }
}

/* ---- the shell --------------------------------------------------------------- */

static void term_free(void)
{
    free(t.main); free(t.alt); free(t.hist);
    t.main = t.alt = t.scr = t.hist = NULL;
}

BOOLEAN ui_term_open(UINT32 w, UINT32 h, UINT32 k, char *err, UINTN cap)
{
    if (t.open) return TRUE;
    const BOOLEAN caps = t.caps;
    memset(&t, 0, sizeof t);
    t.fd = -1; t.caps = caps;
    t.sw = (INT32)w; t.sh = (INT32)h;
    t.k = k ? (INT32)k : 1;
    while (t.k > 1 && ((INT32)w < (80 * 8 + 10) * t.k || (INT32)h < (24 * 16 + 33) * t.k)) t.k--;   /* 80 × 24 before big letters */
    const INT32 cw = 8 * t.k, ch = 16 * t.k, pad = 4 * t.k;
    t.bar = ch + 2 * pad;
    t.cols = (int)(w * 4 / 5) / cw;            /* four fifths of the screen, but 80 × 24 where that fits */
    t.rows = (int)(h * 4 / 5 - (UINT32)t.bar) / ch;
    if (t.cols < 80) t.cols = 80;
    if (t.rows < 24) t.rows = 24;
    const int cfit = ((INT32)w - 2 * pad - 2 * t.k) / cw, rfit = ((INT32)h - t.bar - 2 * pad - 2 * t.k) / ch;
    if (t.cols > cfit) t.cols = cfit;
    if (t.rows > rfit) t.rows = rfit;
    if (t.cols > COLS_MAX) t.cols = COLS_MAX;
    if (t.rows > ROWS_MAX) t.rows = ROWS_MAX;
    if (t.cols < 20 || t.rows < 5) { snprintf(err, cap, "The screen is too small for a terminal."); return FALSE; }
    t.w = t.cols * cw + 2 * pad + 2 * t.k;     /* a frame k thick around it */
    t.h = t.bar + t.rows * ch + 2 * pad + t.k;
    t.x = ((INT32)w - t.w) / 2; t.y = ((INT32)h - t.h) / 2;

    const size_t n = (size_t)(t.cols * t.rows);
    t.main = malloc(n * sizeof(cell_t)); t.alt = malloc(n * sizeof(cell_t));
    t.hist = malloc((size_t)HIST * (size_t)t.cols * sizeof(cell_t));
    if (!t.main || !t.alt || !t.hist) { term_free(); snprintf(err, cap, "Out of memory."); return FALSE; }
    reset_screen();

    /* a clean environment (the VMM's LD_LIBRARY_PATH is Mesa's) · everything for the child is made before the fork */
    char inst[600];
    snprintf(inst, sizeof inst, "OSA_INSTALL=%s", getenv("OSA_INSTALL") ? getenv("OSA_INSTALL") : "");
    char *argv[] = { "sh", NULL };
    char *envp[] = { "TERM=xterm", "HOME=/root", "SHELL=/bin/sh", "USER=root", "LANG=C.UTF-8",
                     "PATH=/usr/sbin:/usr/bin:/sbin:/bin", "PS1=\\w # ", inst, NULL };
    mkdir("/root", 0700);
    struct winsize ws = { .ws_row = (unsigned short)t.rows, .ws_col = (unsigned short)t.cols };
    pid_t pid = forkpty(&t.fd, NULL, NULL, &ws);
    if (pid < 0) {
        snprintf(err, cap, "The terminal could not be opened: %s.", strerror(errno));
        t.fd = -1; term_free();
        return FALSE;
    }
    if (pid == 0) {
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        signal(SIGPIPE, SIG_DFL); signal(SIGHUP, SIG_DFL); signal(SIGINT, SIG_DFL); signal(SIGQUIT, SIG_DFL); signal(SIGCHLD, SIG_DFL);
        struct sched_param sp = { 0 };
        sched_setscheduler(0, SCHED_OTHER, &sp);
        close_range(3, ~0u, 0);                /* the display, the input devices, the log */
        if (chdir("/root")) { /* stays where it is */ }
        execve("/bin/sh", argv, envp);
        _exit(127);
    }
    fcntl(t.fd, F_SETFL, O_NONBLOCK);
    fcntl(t.fd, F_SETFD, FD_CLOEXEC);          /* starting a machine re-execs us */
    t.pid = pid;
    t.swallow = 0x14;                          /* T, still held */
    t.open = t.dirty = TRUE;
    serial_printf("[term] open: %u x %u, pid %u\n", (UINT64)t.cols, (UINT64)t.rows, (UINT64)pid);
    return TRUE;
}

static void term_close(void)
{
    if (!t.open) return;
    if (t.pid > 0) {
        kill(t.pid, SIGHUP);                   /* and the pty's hang-up reaches what runs in front */
        for (int i = 0; i < 8; i++) if (!g_gone[i]) { g_gone[i] = t.pid; break; }
    }
    close(t.fd); t.fd = -1;
    term_free();
    t.open = t.held = FALSE;
    serial_printf("[term] closed\n");
}

BOOLEAN ui_term_tick(void)
{
    for (int i = 0; i < 8; i++) if (g_gone[i] && waitpid(g_gone[i], NULL, WNOHANG) != 0) g_gone[i] = 0;
    if (!t.open) return !t.hot ? FALSE : (t.hot = FALSE, TRUE);     /* the close button was clicked */
    UINT8 b[4096];
    BOOLEAN end = FALSE;
    for (int i = 0; i < 64; i++) {             /* at most 256 KB a frame: a flood leaves the keys alive */
        ssize_t n = read(t.fd, b, sizeof b);
        if (n > 0) { for (ssize_t j = 0; j < n; j++) feed(b[j]); t.dirty = TRUE; continue; }
        if (n < 0 && errno == EINTR) continue;
        end = n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK);
        break;
    }
    if (!end && waitpid(t.pid, NULL, WNOHANG) == t.pid) { t.pid = 0; end = TRUE; }   /* `exit` */
    if (!end) return FALSE;
    term_close();
    t.hot = FALSE;
    return TRUE;
}

/* ---- keys and the mouse -------------------------------------------------------- */

void ui_term_key(UINT16 key, BOOLEAN down, char ch, UINT8 mods)
{
    if (key == 0x3A) { if (down) t.caps = !t.caps; return; }       /* followed while closed too */
    if (!t.open) return;
    if (t.swallow) {                           /* the T of Ctrl+T repeats while it is held */
        if (key == t.swallow) { if (!down) t.swallow = 0; return; }
        if (down && !hotkey_key_is_modifier(key)) t.swallow = 0;
    }
    if (!down || hotkey_key_is_modifier(key) || key == KBD_KEY_PAUSE) return;
    const UINT8 sc = KBD_KEY_CODE(key);
    const BOOLEAN shift = (mods & HOTKEY_MOD_SHIFT) != 0, ctrl = (mods & HOTKEY_MOD_CTRL) != 0;
    const BOOLEAN e0 = KBD_KEY_IS_E0(key) != 0;
    if (e0 && shift && (sc == 0x49 || sc == 0x51)) {               /* Shift+PgUp · PgDn: the scrollback */
        t.view += sc == 0x49 ? t.rows - 1 : 1 - t.rows;
        if (t.view > t.hn) t.view = t.hn;
        if (t.view < 0 || t.scr == t.alt) t.view = 0;
        t.dirty = TRUE;
        return;
    }
    char b[16]; size_t n = 0;
    if (mods & HOTKEY_MOD_ALT) b[n++] = 0x1B;
    const char *s = NULL;
    char one = 0;
    if (e0) switch (sc) {
        case 0x48: s = t.appcur ? "\033OA" : "\033[A"; break;
        case 0x50: s = t.appcur ? "\033OB" : "\033[B"; break;
        case 0x4D: s = t.appcur ? "\033OC" : "\033[C"; break;
        case 0x4B: s = t.appcur ? "\033OD" : "\033[D"; break;
        case 0x47: s = "\033[H"; break;
        case 0x4F: s = "\033[F"; break;
        case 0x52: s = "\033[2~"; break;
        case 0x53: s = "\033[3~"; break;
        case 0x49: s = "\033[5~"; break;
        case 0x51: s = "\033[6~"; break;
        case 0x1C: one = '\r'; break;
        case 0x35: one = '/'; break;
        default: return;
    } else if (sc >= 0x3B && sc <= 0x44) {
        static const char *const f[] = { "\033OP", "\033OQ", "\033OR", "\033OS", "\033[15~", "\033[17~", "\033[18~", "\033[19~", "\033[20~", "\033[21~" };
        s = f[sc - 0x3B];
    } else if (sc == 0x57) s = "\033[23~";
    else if (sc == 0x58) s = "\033[24~";
    else if (sc == 0x01) one = 0x1B;
    else if (sc == 0x0E) one = 0x7F;
    else if (sc == 0x0F) { if (shift) s = "\033[Z"; else one = '\t'; }
    else if (sc == 0x1C) one = '\r';
    else if (sc == 0x37) one = '*';
    else if (sc >= 0x47 && sc <= 0x53) one = "789-456+1230."[sc - 0x47];
    else if (ch) {
        if (t.caps && ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z'))) ch ^= 0x20;
        if (ctrl) {
            if (ch == ' ' || ch == '2') ch = 0;
            else if (ch == '/' || ch == '-') ch = 0x1F;
            else if (ch >= 0x40 && ch < 0x7F) ch &= 0x1F;
        }
        b[n++] = ch;
        send(b, n);
        goto typed;
    } else return;
    if (s) { size_t l = strlen(s); memcpy(b + n, s, l); n += l; }
    else b[n++] = one;
    send(b, n);
typed:
    if (t.view) { t.view = 0; t.dirty = TRUE; }
}

void ui_term_wheel(INT8 delta)
{
    if (!t.open || !delta) return;
    if (t.scr == t.alt) {                      /* vi · less: the wheel is the arrow keys */
        for (int i = 0; i < 3; i++) send(delta > 0 ? (t.appcur ? "\033OA" : "\033[A") : (t.appcur ? "\033OB" : "\033[B"), 3);
        return;
    }
    t.view += delta > 0 ? 3 : -3;
    if (t.view > t.hn) t.view = t.hn;
    if (t.view < 0) t.view = 0;
    t.dirty = TRUE;
}

/* The close button: a square at the right end of the title bar. */
static BOOLEAN on_close(INT32 x, INT32 y)
{
    return x >= t.x + t.w - t.k - t.bar * 3 / 2 && x < t.x + t.w && y >= t.y && y < t.y + t.bar;
}

BOOLEAN ui_term_pointer(INT32 x, INT32 y)
{
    if (!t.open) return FALSE;
    if (t.held) {                              /* it may hang over the edges, but a piece of the title bar stays in reach */
        const INT32 keep = 4 * t.bar;
        INT32 nx = x - t.hx, ny = y - t.hy;
        if (nx > t.sw - keep) nx = t.sw - keep;
        if (nx < keep - t.w)  nx = keep - t.w;
        if (ny > t.sh - t.bar) ny = t.sh - t.bar;
        if (ny < 0) ny = 0;
        if (nx == t.x && ny == t.y) return FALSE;
        t.x = nx; t.y = ny;
        return TRUE;
    }
    const BOOLEAN hot = on_close(x, y);
    if (hot != t.hot) { t.hot = hot; t.dirty = TRUE; }
    return FALSE;
}

void ui_term_press(INT32 x, INT32 y)
{
    if (!t.open) return;
    if (on_close(x, y)) { term_close(); t.hot = TRUE; }            /* the next tick says it closed */
    else if (x >= t.x && x < t.x + t.w && y >= t.y && y < t.y + t.bar) { t.held = TRUE; t.hx = x - t.x; t.hy = y - t.y; }
}

BOOLEAN ui_term_release(INT32 x, INT32 y)
{
    if (!t.held) return FALSE;
    const BOOLEAN moved = ui_term_pointer(x, y);
    t.held = FALSE;
    return moved;
}

/* ---- drawing -------------------------------------------------------------------- */

/* the box may hang over the screen's edges */
static void fill(surface_t *s, INT32 x, INT32 y, INT32 w, INT32 h, UINT32 rgb)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (w > 0 && h > 0) ui_fill_rect(s, (UINT32)x, (UINT32)y, (UINT32)w, (UINT32)h, rgb);
}

static UINT32 colour(UINT32 c, UINT32 def, BOOLEAN bright)
{
    static const UINT32 pal[16] = { 0x000000, 0xCD3131, 0x0DBC79, 0xC8C010, 0x3B78FF, 0xBC3FBC, 0x11A8CD, 0xCCCCCC,
                                    0x767676, 0xF14C4C, 0x23D18B, 0xF5F543, 0x6CA0FF, 0xD670D6, 0x29B8DB, 0xFFFFFF };
    if (c & C_DEF) return def;
    if (c & C_RGB) return c & 0xFFFFFF;
    if (c < 16) return pal[bright && c < 8 ? c + 8 : c];
    if (c >= 232) return (8 + (c - 232) * 10) * 0x010101u;
    c -= 16;
    const UINT32 r = c / 36, g = c / 6 % 6, b = c % 6;
    return (r ? 55 + r * 40 : 0) << 16 | (g ? 55 + g * 40 : 0) << 8 | (b ? 55 + b * 40 : 0);
}

static void draw_cell(surface_t *s, INT32 px, INT32 py, const cell_t *c, BOOLEAN cursor)
{
    UINT32 fg = colour(c->fg, (c->fl & F_BOLD) ? 0xFFFFFF : 0xCCCCCC, (c->fl & F_BOLD) != 0), bg = colour(c->bg, 0x000000, FALSE);
    if (((c->fl & F_REV) != 0) != cursor) { UINT32 x = fg; fg = bg; bg = x; }
    UINT32 gw = 8;
    if (px >= t.sw || py >= t.sh || px + 16 * t.k <= 0) return;
    const UINT8 *g = c->cp > ' ' ? ui_glyph_bits(c->cp, &gw) : NULL;
    fill(s, px, py, (INT32)gw * t.k, (16 * t.k), bg);
    if (g)
        for (INT32 y = 0; y < 16; y++) {
            const UINT32 bits = gw == 16 ? (UINT32)g[y * 2] << 8 | g[y * 2 + 1] : (UINT32)g[y] << 8;
            for (INT32 x = 0; x < (INT32)gw; x++) {
                INT32 n = 0;
                while (x + n < (INT32)gw && (bits & (0x8000u >> (x + n)))) n++;
                if (n) { fill(s, (px + x * t.k), (py + y * t.k), (n * t.k), t.k, fg); x += n; }
            }
        }
    if (c->fl & F_UNDER) fill(s, px, (py + 15 * t.k), (INT32)gw * t.k, t.k, fg);
}

void ui_term_draw(surface_t *s, BOOLEAN always)
{
    if (!t.open || !(t.dirty || always)) return;
    t.dirty = FALSE;
    const INT32 k = t.k, pad = 4 * k, cw = 8 * k, ch = 16 * k;
    fill(s, t.x, t.y, t.w, t.h, 0x000000);
    fill(s, t.x, t.y, t.w, t.bar, 0x333333);
    ui_text_style_t st = { .fg = 0xE6E6E6, .scale = (UINT32)k };
    ui_gfx_text(s, t.x + 2 * pad, t.y + pad, TITLE, &st);
    const INT32 bw = t.bar * 3 / 2, bx = t.x + t.w - k - bw;       /* ✕, drawn: two strokes the text's weight */
    if (t.hot) fill(s, bx, t.y, (bw + k), t.bar, 0xC42B1C);
    const INT32 cx = bx + bw / 2 - 5 * k, cy = t.y + t.bar / 2 - 5 * k;
    for (INT32 i = 0; i < 10; i++) {
        fill(s, (cx + i * k), (cy + i * k), k, k, 0xFFFFFF);
        fill(s, (cx + (9 - i) * k), (cy + i * k), k, k, 0xFFFFFF);
    }
    const INT32 ox = t.x + k + pad, oy = t.y + t.bar + pad;
    for (int y = 0; y < t.rows; y++) {
        const int back = t.view - y;           /* > 0: from the scrollback, that many lines before the screen */
        const cell_t *r = back > 0 ? t.hist + ((t.hhead - back + HIST) % HIST) * t.cols : row(y - t.view);
        for (int x = 0; x < t.cols; x++) {
            if ((r[x].fl & F_TAIL) && x) continue;                 /* its left half drew it */
            draw_cell(s, ox + x * cw, oy + y * ch, &r[x], t.cur_on && back <= 0 && x == t.c.x && y - t.view == t.c.y);
        }
    }
    ui_gfx_frame(s, t.x, t.y, t.w, t.h, (UINT32)k, 0x5A5A5A, 255);
    const INT32 x0 = t.x < 0 ? 0 : t.x, x1 = t.x + t.w > t.sw ? t.sw : t.x + t.w, y1 = t.y + t.h > t.sh ? t.sh : t.y + t.h;
    surface_dirty_mark_rect(s, (UINT32)x0, (UINT32)t.y, (UINT32)(x1 - x0), (UINT32)(y1 - t.y));
}
#endif /* !_WIN32 */
