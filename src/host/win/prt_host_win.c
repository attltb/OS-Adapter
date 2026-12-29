/*
 * host/win/prt_host_win.c — guest/port/prt_host.h on Windows (§win-prt · docs/device/DESIGN-SERIAL-LPT.md §8.6):
 * the host printers are the Windows spooler's — «win:<printer name>» — and a job goes to one as PWG raster pages
 * drawn by GDI (host/win/spool_win.c).  CUPS · IPP direct · USB direct (prt_host.c · prt_usb.c) are the Linux
 * ways to a printer without a host OS that manages it; on Windows the OS manages every printer, network and USB
 * ones too, and lists them all.
 */
#include "guest/port/prt_host.h"
#include "tools/serial.h"
#include <pthread.h>
#include <string.h>

int osa_win_printers(char (*names)[96], int max, int *def);
int osa_win_print_pwg(const char *name, const char *file, const char *title, char *err, size_t cap);

static prt_host_t      g_last[16];
static int             g_nlast;
static pthread_mutex_t g_last_mtx = PTHREAD_MUTEX_INITIALIZER;

int prt_host_list(prt_host_t *out, int max)
{
    static char names[32][96];
    int def = -1, nn = osa_win_printers(names, 32, &def), n = 0;
    for (int i = 0; i < nn && n < max; i++, n++) {
        snprintf(out[n].id, sizeof out[n].id, "win:%s", names[i]);
        snprintf(out[n].label, sizeof out[n].label, "%.48s%s", names[i], i == def ? " (default)" : "");
    }
    pthread_mutex_lock(&g_last_mtx);
    g_nlast = n < 16 ? n : 16;
    memcpy(g_last, out, (size_t)g_nlast * sizeof *out);
    pthread_mutex_unlock(&g_last_mtx);
    return n;
}

BOOLEAN prt_host_id_at(int i, char *out, size_t cap)
{
    BOOLEAN ok = FALSE;
    pthread_mutex_lock(&g_last_mtx);
    if (i >= 0 && i < g_nlast) { snprintf(out, cap, "%s", g_last[i].id); ok = TRUE; }
    pthread_mutex_unlock(&g_last_mtx);
    return ok;
}

void prt_host_label(const char *id, char *out, size_t cap)
{
    pthread_mutex_lock(&g_last_mtx);
    for (int i = 0; i < g_nlast; i++)
        if (!strcmp(g_last[i].id, id)) {
            snprintf(out, cap, "%s", g_last[i].label);
            pthread_mutex_unlock(&g_last_mtx);
            return;
        }
    pthread_mutex_unlock(&g_last_mtx);
    snprintf(out, cap, "%s", !strncmp(id, "win:", 4) ? id + 4 : id);   /* cups: · ipp:// · usb: — another OS's */
}

/* A Windows printer takes pages (PWG raster, 8-bit gray, 300 dpi — GDI scales them to the printer).  Another OS's
 * printer id (a machine set up on Linux) is not here. */
BOOLEAN prt_host_format(const char *id, prt_fmt_t *fmt, unsigned *dpi, BOOLEAN *pjl)
{
    *fmt = PRT_FMT_PWG; *dpi = 300; *pjl = FALSE;
    if (strncmp(id, "win:", 4)) { serial_printf("[PRT] %a is not a printer of this Windows\n", id); return FALSE; }
    static char names[32][96];
    int def, n = osa_win_printers(names, 32, &def);
    for (int i = 0; i < n; i++) if (!strcmp(names[i], id + 4)) return TRUE;
    serial_printf("[PRT] %a: Windows has no such printer now\n", id + 4);
    return FALSE;
}

BOOLEAN prt_host_print(const char *id, const char *file, prt_fmt_t fmt, const char *title)
{
    char err[300];
    if (strncmp(id, "win:", 4) || fmt != PRT_FMT_PWG) return FALSE;
    if (osa_win_print_pwg(id + 4, file, title, err, sizeof err) != 0) {
        serial_printf("[PRT] %a: %a\n", id + 4, err);
        return FALSE;
    }
    serial_printf("[PRT] sent to the Windows printer %a\n", id + 4);
    return TRUE;
}
