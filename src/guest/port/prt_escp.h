#ifndef GUEST_PORT_PRT_ESCP_H
#define GUEST_PORT_PRT_ESCP_H

#include <efi.h>

/* Epson ESC/P 2 dot-matrix printer on a parallel port — 86Box's model
 * (prt_escp.c), printing each job to a PDF in the machine folder's PRINTOUT/.
 * docs/device/DESIGN-SERIAL-LPT.md §8. */

typedef struct {
    UINT8   output;    /* 0 PDF File (machine folder PRINTOUT/) · 1 Host Printer */
    char    host[96];  /* Host Printer: prt_host.h id (cups:<q> · ipp://…) */
    UINT8   paper;     /* 0 Letter · 1 A4 · 2 Legal (sideways) · 3 B4 (sideways) — 86Box order */
    UINT8   quality;   /* 0 Draft · 1 (Near) Letter Quality */
    BOOLEAN auto_lf;   /* CR also feeds a line (the printer's DIP switch) */
} prt_escp_cfg_t;

/* Plug a printer into LPT<port+1>.  Plugging the same settings again is a
 * no-op; a new Output / Host printer applies from the next job; a new paper,
 * quality or Auto LF re-creates it (a running job is finished first).
 * FALSE = no printer (no port, or no fonts — the log says which). */
BOOLEAN prt_escp_plug(int port, const prt_escp_cfg_t *cfg);
/* Pull the cable: whatever is on the page goes out and the job's PDF is closed. */
void    prt_escp_unplug(int port);
/* The machine goes away (power off · reset re-exec · exit): finish every job and
 * wait (bounded) until its PDF / host print is out. */
void    prt_escp_shutdown(void);

#endif
