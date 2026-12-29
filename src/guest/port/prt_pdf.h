#ifndef GUEST_PORT_PRT_PDF_H
#define GUEST_PORT_PRT_PDF_H

#include <stdint.h>

/* A printer's output: one print job = one PDF in the machine folder's PRINTOUT/
 * (PRINTnnnn.PDF), one page image per sheet.  docs/device/DESIGN-SERIAL-LPT.md §8.
 *
 * The caller (the printer model, on the vCPU) only copies pages into a queue;
 * a writer thread compresses them and writes the file, so a page costs the
 * guest one memcpy, not a deflate.  While a job is open the file is
 * PRINTnnnn.PDF.part — a PDF is readable only once its trailer is written, so
 * the user sees nothing half-written under the real name. */

typedef struct prt_pdf prt_pdf_t;

/* Start the writer thread.  Call where the printer is plugged in (machine
 * init · Setup) — never from the guest's I/O path (prt_pdf.c).  Idempotent. */
void prt_pdf_start(void);

/* A new job.  `host` = a host printer id (prt_host.h) the job also goes to
 * when it closes, NULL/"" = PDF only.  NULL = nowhere to put it (no machine
 * folder) — logged once. */
prt_pdf_t *prt_pdf_open(const char *host);

/* Append a page: 8-bit palette indices (`pitch` bytes per row) and the 256
 * RGB entries they index.  `dpi` sets the sheet size (w/dpi × h/dpi inches).
 * Copies the pixels; the caller may reuse its buffer at once. */
void prt_pdf_page(prt_pdf_t *job, const uint8_t *pixels, unsigned w, unsigned h,
                  unsigned pitch, const uint8_t pal_rgb[768], unsigned dpi);

/* End the job: the PDF gets its page tree and trailer and its real name. */
void prt_pdf_close(prt_pdf_t *job);

/* Wait until everything queued is on disk (VMM exit). */
void prt_pdf_drain(void);

#endif
