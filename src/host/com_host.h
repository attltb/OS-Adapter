#ifndef HOST_COM_HOST_H
#define HOST_COM_HOST_H

#include <efi.h>
#include <stddef.h>

/* A serial port of THIS computer, as what the guest's COM port is wired to
 * (docs/device/DESIGN-SERIAL-LPT.md §9).  host/com_host.c = Linux (tty),
 * host/win/com_host_win.c = Windows (COMn).  The one user is guest/port/com_pass.c;
 * every call but hcom_list / hcom_wake is made on its worker thread.
 *
 * A port is named by one string (the `host_port` option), the same on both:
 *   com:<n>                            the board's (or a card's) port n — ttyS<n-1> · COM<n>
 *   usb:<vid>:<pid>:<serial>:<iface>   a USB adapter, whatever name it got today
 *   /dev/...                           a tty by path (a virtual one; ini only)
 * Two alike without a serial number get "#2" appended, in name order. */

#define HCOM_ID_LEN    96
#define HCOM_LABEL_LEN 64

typedef struct {
    char    id[HCOM_ID_LEN];
    char    label[HCOM_LABEL_LEN];
    char    node[64];           /* what to open: /dev/ttyUSB0 · COM3 */
    BOOLEAN denied;             /* this user may not open it */
    BOOLEAN adapter;            /* a USB serial adapter chip (Linux: ttyUSB) — not a phone or a board that speaks CDC-ACM */
    char    path[32];           /* USB: where it is plugged in, «1-2.3» (Linux) */
} hcom_info_t;

typedef struct hcom_s hcom_t;

/* The ports there are now, by name.  Opens none of them. */
int     hcom_list(hcom_info_t *out, int max);

hcom_t *hcom_new(void);
void    hcom_free(hcom_t *h);

/* Open `info`'s port raw, no flow control of its own.  FALSE + why. */
BOOLEAN hcom_open(hcom_t *h, const hcom_info_t *info, char *why, size_t cap);
void    hcom_close(hcom_t *h);

/* Received units: the byte, with the 16550 LSR error bits (PE 04 · FE 08 · BI 10)
 * in the high byte.  0 = nothing now, -1 = the port is gone. */
int     hcom_read(hcom_t *h, UINT16 *out, int max);
/* Bytes taken (may be fewer), -1 = gone. */
int     hcom_write(hcom_t *h, const UINT8 *b, int n);
/* Bytes taken by hcom_write that are not on the wire yet, as far as is known. */
int     hcom_outq(hcom_t *h);

void    hcom_set_line(hcom_t *h, UINT8 lcr, UINT32 baud);     /* the 16550's LCR, bit 6 = break */
void    hcom_set_mctrl(hcom_t *h, BOOLEAN dtr, BOOLEAN rts);

/* The input lines as the high nibble of a 16550 MSR (CTS 10 · DSR 20 · RI 40 · DCD 80),
 * or -1 when this port has none (a virtual tty). */
int     hcom_get_msr(hcom_t *h);

/* Until something was received (if want_rx), hcom_wake, or `us` passed. */
void    hcom_wait(hcom_t *h, UINT32 us, BOOLEAN want_rx);
void    hcom_wake(hcom_t *h);                                  /* any thread */

#endif
