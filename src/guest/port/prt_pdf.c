/*
 * prt_pdf.c — printer pages → PDF in the machine folder's PRINTOUT/.
 *
 * File layout (written front to back, nothing seeks back):
 *   obj 1          Catalog                       — written at close
 *   obj 2          Pages (Kids = every page)     — written at close
 *   obj 3+3k       page k's image (Flate, /Indexed /DeviceRGB 255)
 *   obj 4+3k       page k's content stream («draw the image over the sheet»)
 *   obj 5+3k       page k's Page dictionary (/Parent 2 0 R)
 *   xref · trailer                               — written at close
 * Objects may appear in any order as long as the xref says where; writing the
 * page tree last is what lets a job grow page by page without knowing its end.
 *
 * Threads: prt_pdf_open/page/close are called on the vCPU and only queue.
 * One writer thread owns every FILE and job struct.  ★It is started by
 * prt_pdf_start() when the printer is plugged in, never from the page path:
 * that path runs inside the ring-0 runtime VM (docs/cpu/DESIGN-JIT-RING0.md
 * §2.3), where creating a thread is the one system call that cannot be
 * forwarded — the first page stopped the VMM.  (A full queue's wait and the
 * file-less mallocs are ordinary forwarded calls.)
 */

#include "host/mono_wait.h"
#include "guest/port/prt_pdf.h"
#include "guest/port/prt_host.h"
#include <efi.h>
#include "fs/meta.h"
#include "tools/serial.h"

#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#define PRINTOUT_DIR "PRINTOUT"
#define QUEUE_MAX    16          /* pages in flight before the guest waits (~12 MB each at A4/360 dpi) */

struct prt_pdf {
    FILE    *f;
    char     name[1024];         /* …/PRINTnnnn.PDF */
    char     part[1024 + 8];     /* …/PRINTnnnn.PDF.part while open */
    unsigned pages;
    long    *off;                /* byte offset of each object, [0] unused */
    unsigned off_cap;
    BOOLEAN  failed;             /* a write failed: drop the rest, delete at close */

    /* Output = Host Printer (§8.6): the job also goes to `host` at close.  The
     * PDF is written either way — it is what CUPS / a PDF-capable printer gets,
     * and what stays in PRINTOUT/ if the printer cannot be reached. */
    char      host[PRT_HOST_ID_LEN];   /* "" = PDF only */
    BOOLEAN   host_probed;
    prt_fmt_t host_fmt;
    unsigned  host_dpi;
    BOOLEAN   host_pjl;
    FILE     *doc;                     /* PWG · PCL · PS beside the PDF, when the printer wants that */
    char      doc_name[1024 + 8];
};

typedef enum { OP_PAGE, OP_CLOSE } op_kind_t;

typedef struct op {
    struct op  *next;
    op_kind_t   kind;
    prt_pdf_t  *job;
    uint8_t    *pixels;          /* OP_PAGE: w*h, tightly packed */
    unsigned    w, h, dpi;
    uint8_t     pal[768];
} op_t;

static pthread_mutex_t g_mtx  = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cond = PTHREAD_COND_INITIALIZER;   /* queue changed (either way) */
static op_t           *g_head, *g_tail;
static unsigned        g_depth;
static BOOLEAN         g_busy;       /* the writer is working on an op it took */
static BOOLEAN         g_started;

/* ------------------------------------------------------------------ */
/* Writer side                                                          */
/* ------------------------------------------------------------------ */

static void mark(prt_pdf_t *j, unsigned obj)
{
    if (obj >= j->off_cap) {
        unsigned cap = j->off_cap ? j->off_cap * 2 : 64;
        while (cap <= obj) cap *= 2;
        long *n = realloc(j->off, cap * sizeof *n);
        if (!n) { j->failed = TRUE; return; }
        memset(n + j->off_cap, 0, (cap - j->off_cap) * sizeof *n);
        j->off = n; j->off_cap = cap;
    }
    j->off[obj] = ftell(j->f);
}

/* PRINTnnnn: one past the highest number in the folder, .part files included
 * (a job still being written owns its number). */
static unsigned next_number(const char *dir)
{
    unsigned best = 0;
    DIR *d = opendir(dir);
    if (!d) return 1;
    struct dirent *e;
    while ((e = readdir(d))) {
        unsigned n;
        if (sscanf(e->d_name, "PRINT%4u", &n) == 1 && n > best) best = n;
    }
    closedir(d);
    return best + 1;
}

static BOOLEAN job_begin(prt_pdf_t *j)
{
    const char *root = meta_mount_path();
    if (!root) return FALSE;
    char dir[900];
    snprintf(dir, sizeof dir, "%s/" PRINTOUT_DIR, root);
    if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
        serial_printf("[PRT] cannot create %a (errno %d)\n", dir, (INT64)errno);
        return FALSE;
    }
    unsigned n = next_number(dir);
    snprintf(j->name, sizeof j->name, "%s/PRINT%04u.PDF", dir, n);
    snprintf(j->part, sizeof j->part, "%s.part", j->name);
    j->f = fopen(j->part, "wb");
    if (!j->f) {
        serial_printf("[PRT] cannot create %a (errno %d)\n", j->part, (INT64)errno);
        return FALSE;
    }
    /* The binary comment line tells transfer tools the file is not text. */
    fputs("%PDF-1.4\n%\xE2\xE3\xCF\xD3\n", j->f);
    return TRUE;
}

static void write_page(prt_pdf_t *j, const op_t *op)
{
    if (j->failed) return;
    if (!j->f && !job_begin(j)) { j->failed = TRUE; return; }

    if (j->host[0] && !j->host_probed) {
        j->host_probed = TRUE;
        if (!prt_host_format(j->host, &j->host_fmt, &j->host_dpi, &j->host_pjl)) {
            serial_printf("[PRT] %a cannot be reached — this job stays a PDF\n", j->host);
            j->host[0] = 0;
        } else if (j->host_fmt != PRT_FMT_PDF) {
            static const char *const ext[] = { "", "PWG", "PCL", "PS" };
            snprintf(j->doc_name, sizeof j->doc_name, "%.1000s.%s", j->part, ext[j->host_fmt]);
            if ((j->doc = fopen(j->doc_name, "wb"))) prt_doc_begin(j->doc, j->host_fmt, j->host_pjl);
        }
    }
    if (j->doc)
        prt_doc_page(j->doc, j->host_fmt, op->pixels, op->w, op->h, op->pal, op->dpi, j->host_dpi, j->pages + 1);

    uLong   raw = (uLong)op->w * op->h;
    uLongf  zl  = compressBound(raw);
    Bytef  *z   = malloc(zl);
    if (!z || compress2(z, &zl, op->pixels, raw, 6) != Z_OK) {
        free(z);
        j->failed = TRUE;
        return;
    }

    unsigned k   = j->pages;
    unsigned img = 3 + 3 * k, cnt = img + 1, pg = img + 2;
    /* The sheet in points; the image is stretched over all of it. */
    double pw = op->w * 72.0 / op->dpi, ph = op->h * 72.0 / op->dpi;

    mark(j, img);
    fprintf(j->f, "%u 0 obj\n<< /Type /XObject /Subtype /Image /Width %u /Height %u\n"
                  "   /ColorSpace [/Indexed /DeviceRGB 255 <", img, op->w, op->h);
    for (int i = 0; i < 768; i++) fprintf(j->f, "%02X", op->pal[i]);
    fprintf(j->f, ">]\n   /BitsPerComponent 8 /Interpolate false /Filter /FlateDecode /Length %lu >>\nstream\n",
            (unsigned long)zl);
    fwrite(z, 1, zl, j->f);
    fputs("\nendstream\nendobj\n", j->f);
    free(z);

    char content[128];
    int  cl = snprintf(content, sizeof content, "q %.4f 0 0 %.4f 0 0 cm /Im0 Do Q\n", pw, ph);
    mark(j, cnt);
    fprintf(j->f, "%u 0 obj\n<< /Length %d >>\nstream\n%sendstream\nendobj\n", cnt, cl, content);

    mark(j, pg);
    fprintf(j->f, "%u 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 %.4f %.4f]\n"
                  "   /Resources << /XObject << /Im0 %u 0 R >> >> /Contents %u 0 R >>\nendobj\n",
            pg, pw, ph, img, cnt);

    if (ferror(j->f)) { j->failed = TRUE; return; }
    j->pages++;
}

static void write_close(prt_pdf_t *j)
{
    if (j->f && !j->failed && j->pages) {
        mark(j, 1);
        fputs("1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n", j->f);
        mark(j, 2);
        fprintf(j->f, "2 0 obj\n<< /Type /Pages /Count %u /Kids [", j->pages);
        for (unsigned k = 0; k < j->pages; k++) fprintf(j->f, " %u 0 R", 5 + 3 * k);
        fputs(" ] >>\nendobj\n", j->f);

        unsigned nobj = 3 + 3 * j->pages;          /* objects 0 .. nobj-1 */
        long xref = ftell(j->f);
        fprintf(j->f, "xref\n0 %u\n0000000000 65535 f \n", nobj);
        for (unsigned o = 1; o < nobj; o++) fprintf(j->f, "%010ld 00000 n \n", j->off[o]);
        fprintf(j->f, "trailer\n<< /Size %u /Root 1 0 R >>\nstartxref\n%ld\n%%%%EOF\n", nobj, xref);
    }
    BOOLEAN ok = j->f && !j->failed && j->pages;
    if (j->f) {
        if (fflush(j->f) != 0 || fsync(fileno(j->f)) != 0) ok = FALSE;
        if (fclose(j->f) != 0) ok = FALSE;
    }
    if (j->doc) {
        prt_doc_end(j->doc, j->host_fmt, j->host_pjl, j->pages);
        if (fclose(j->doc) != 0) ok = FALSE;
    }
    if (ok && rename(j->part, j->name) == 0) {
        serial_printf("[PRT] job done: %a (%u page%a)\n", j->name, (UINT64)j->pages, j->pages == 1 ? "" : "s");
        if (j->host[0]) {
            /* Sent = the PDF was only the vehicle; not sent = it is the user's copy. */
            const char *doc = j->doc ? j->doc_name : j->name;
            char title[64];
            const char *base = strrchr(j->name, '/');
            snprintf(title, sizeof title, "OS Adapter %.40s", base ? base + 1 : j->name);
            if (prt_host_print(j->host, doc, j->host_fmt, title)) unlink(j->name);
            else serial_printf("[PRT] not printed — kept as %a\n", j->name);
        }
        if (j->doc) unlink(j->doc_name);
    } else if (j->f) {
        serial_printf("[PRT] job failed: %a — not kept\n", j->part);
        unlink(j->part);
        if (j->doc) unlink(j->doc_name);
    }
    free(j->off);
    free(j);
}

static void *writer(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_mtx);
        while (!g_head) pthread_cond_wait(&g_cond, &g_mtx);
        op_t *op = g_head;
        g_head = op->next;
        if (!g_head) g_tail = NULL;
        g_depth--;
        g_busy = TRUE;
        pthread_cond_broadcast(&g_cond);
        pthread_mutex_unlock(&g_mtx);

        if (op->kind == OP_PAGE) write_page(op->job, op);
        else                     write_close(op->job);
        free(op->pixels);
        free(op);

        pthread_mutex_lock(&g_mtx);
        g_busy = FALSE;
        pthread_cond_broadcast(&g_cond);
        pthread_mutex_unlock(&g_mtx);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* vCPU side                                                            */
/* ------------------------------------------------------------------ */

void prt_pdf_start(void)
{
    pthread_mutex_lock(&g_mtx);
    if (!g_started) {
        pthread_t t;
        if (pthread_create(&t, NULL, writer, NULL) == 0) {
            pthread_detach(t);
            g_started = TRUE;
        } else {
            serial_printf("[PRT] cannot start the PDF writer — printed pages are dropped\n");
        }
    }
    pthread_mutex_unlock(&g_mtx);
}

static void enqueue(op_t *op)
{
    pthread_mutex_lock(&g_mtx);
    if (!g_started) {                    /* prt_pdf_start failed: nowhere to go */
        pthread_mutex_unlock(&g_mtx);
        free(op->pixels);
        if (op->kind == OP_CLOSE) free(op->job);
        free(op);
        return;
    }
    /* A guest that prints faster than pages compress waits here, as it would
     * on a printer whose buffer is full. */
    while (g_started && g_depth >= QUEUE_MAX) pthread_cond_wait(&g_cond, &g_mtx);
    op->next = NULL;
    if (g_tail) g_tail->next = op; else g_head = op;
    g_tail = op;
    g_depth++;
    pthread_cond_broadcast(&g_cond);
    pthread_mutex_unlock(&g_mtx);
}

prt_pdf_t *prt_pdf_open(const char *host)
{
    if (!meta_mount_path()) {
        static BOOLEAN told;
        if (!told) { told = TRUE; serial_printf("[PRT] no machine folder — printed pages are dropped\n"); }
        return NULL;
    }
    prt_pdf_t *j = calloc(1, sizeof(prt_pdf_t));
    if (j && host && *host) snprintf(j->host, sizeof j->host, "%s", host);
    return j;
}

void prt_pdf_page(prt_pdf_t *job, const uint8_t *pixels, unsigned w, unsigned h,
                  unsigned pitch, const uint8_t pal_rgb[768], unsigned dpi)
{
    if (!job) return;
    op_t *op = calloc(1, sizeof *op);
    uint8_t *px = malloc((size_t)w * h);
    if (!op || !px) { free(op); free(px); return; }
    for (unsigned y = 0; y < h; y++) memcpy(px + (size_t)y * w, pixels + (size_t)y * pitch, w);
    op->kind = OP_PAGE; op->job = job; op->pixels = px;
    op->w = w; op->h = h; op->dpi = dpi;
    memcpy(op->pal, pal_rgb, sizeof op->pal);
    enqueue(op);
}

void prt_pdf_close(prt_pdf_t *job)
{
    if (!job) return;
    op_t *op = calloc(1, sizeof *op);
    if (!op) return;                     /* leaks the job; the .part stays — nothing else to do */
    op->kind = OP_CLOSE; op->job = job;
    enqueue(op);
}

void prt_pdf_drain(void)
{
    /* Bounded: a host printer that does not answer costs its socket timeouts
     * (30 s), and power-off / reset must not hang on it.  What is not done by
     * then stays a .part / PDF in PRINTOUT/. */
    const struct timespec until = mono_deadline(70 * 1000);
    pthread_mutex_lock(&g_mtx);
    while (g_started && (g_head || g_busy))
        if (cond_wait_until(&g_cond, &g_mtx, &until) == ETIMEDOUT) {
            serial_printf("[PRT] gave up waiting for the printer output\n");
            break;
        }
    pthread_mutex_unlock(&g_mtx);
}
