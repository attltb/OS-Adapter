#ifndef GUEST_PORT_PRT_HOST_H
#define GUEST_PORT_PRT_HOST_H

#include <efi.h>
#include <stdint.h>
#include <stdio.h>

/* A printer of THIS computer, as the guest printer's output (Setup ▶ LPT1 ▶
 * Settings ▶ Output = Host Printer).  docs/device/DESIGN-SERIAL-LPT.md §8.6.
 *
 * A printer is named by one string (the `host_printer` option):
 *   cups:<queue>                 a CUPS queue — CUPS converts the PDF for it
 *   ipp://<addr>:<port>/<path>   an IPP printer on the LAN (IPP Everywhere,
 *                                driverless) — gets the PDF if it takes PDF,
 *                                else PWG raster made from the pages
 *   usb:<vid>:<pid>:<serial>     a USB printer of this computer (§8.7): IPP over
 *                                USB when it has it, else the printer class
 *                                with the language its 1284 ID names.  Listed
 *                                only while Host USB ▶ Allow Printer Conversion
 * Nothing here runs on the vCPU: discovery runs on the Setup thread, printing
 * on the PDF writer thread. */

#define PRT_HOST_ID_LEN    96
#define PRT_HOST_LABEL_LEN 64

typedef struct {
    char id[PRT_HOST_ID_LEN];
    char label[PRT_HOST_LABEL_LEN];
} prt_host_t;

/* What can be printed to right now: CUPS queues (when libcups is there) and IPP
 * printers answering an mDNS query (~0.8 s).  Remembers the result for
 * prt_host_label.  Returns the count. */
int prt_host_list(prt_host_t *out, int max);

/* The id of entry `i` of the last list (what a Setup popup row picked). */
BOOLEAN prt_host_id_at(int i, char *out, size_t cap);

/* A readable name for `id`: the label of the last list, else the id shortened. */
void prt_host_label(const char *id, char *out, size_t cap);

/* ---- printing (the PDF writer thread) ---- */

typedef enum { PRT_FMT_PDF, PRT_FMT_PWG, PRT_FMT_PCL, PRT_FMT_PS } prt_fmt_t;

/* Which document the printer wants, and at what resolution.
 *   CUPS: PDF.
 *   IPP (network · IPP over USB): PDF when it lists application/pdf, else PWG
 *   raster at one of its resolutions (nearest to 360).
 *   USB printer class (usblp): by its 1284 command set — PWG raster · PDF ·
 *   PCL · PostScript, in that order; *pjl = it also speaks PJL.
 * FALSE = cannot reach it, or it takes none of these (logged). */
BOOLEAN prt_host_format(const char *id, prt_fmt_t *fmt, unsigned *dpi, BOOLEAN *pjl);

/* Send `file` (`fmt`) as one job named `title`.  FALSE = not accepted (logged). */
BOOLEAN prt_host_print(const char *id, const char *file, prt_fmt_t fmt, const char *title);

/* Write a document in `fmt` (not PDF — prt_pdf.c does that) from the printer
 * model's pages: 8-bit palette indices at src_dpi, out at dst_dpi.  prt_doc.c */
void prt_doc_begin(FILE *f, prt_fmt_t fmt, BOOLEAN pjl);
void prt_doc_page(FILE *f, prt_fmt_t fmt, const uint8_t *pixels, unsigned w, unsigned h,
                  const uint8_t pal_rgb[768], unsigned src_dpi, unsigned dst_dpi, unsigned pageno);
void prt_doc_end(FILE *f, prt_fmt_t fmt, BOOLEAN pjl, unsigned pages);

#endif
