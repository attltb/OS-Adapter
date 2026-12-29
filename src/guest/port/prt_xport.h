#ifndef GUEST_PORT_PRT_XPORT_H
#define GUEST_PORT_PRT_XPORT_H

/* Internal to the host-printer code (prt_host.c · prt_usb.c): the byte pipe an
 * IPP request travels — a TCP connection to a network printer, or the bulk
 * endpoints of a USB printer's IPP-over-USB interface (USB-IF «IPP over USB»:
 * HTTP carried unchanged over class 7/1/4).  docs/device/DESIGN-SERIAL-LPT.md §8.7. */

#include <efi.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

typedef struct xport {
    BOOLEAN (*send)(struct xport *, const void *, size_t);   /* all of it, or FALSE */
    ssize_t (*recv)(struct xport *, void *, size_t);          /* >0 bytes · 0/-1 = done/failed */
    void    (*close)(struct xport *);
    int      fd;
    /* USB */
    int      iface;
    uint8_t  ep_in, ep_out;
    BOOLEAN  reattach;          /* a kernel driver was on the interface — give it back */
    /* HTTP */
    char     host_hdr[80];      /* Host: */
    char     path[128];         /* POST path */
    char     uri[160];          /* printer-uri attribute */
    char     name[96];          /* for the log */
} xport_t;

/* ---- prt_usb.c ---- */

#define PRT_USB_MAX 8

typedef struct {
    char     id[96];            /* usb:VVVV:PPPP:<serial> */
    char     label[64];
    unsigned bus, dev;
    BOOLEAN  ipp;               /* has an IPP-over-USB interface (7/1/4) */
    int      ipp_if, ipp_alt;
    uint8_t  ipp_in, ipp_out;
    char     lp[32];            /* /dev/usb/lpN of its printer-class interface (usblp), "" = none */
} usbprt_t;

/* Printers on this computer's USB (sysfs). */
int     prt_usb_scan(usbprt_t *out, int max);
/* The one with this id, plugged in now. */
BOOLEAN prt_usb_find(const char *id, usbprt_t *out);
/* Open the IPP-over-USB interface as an xport (claims it; close releases). */
BOOLEAN prt_usb_ipp_open(const usbprt_t *p, xport_t *x);
/* usblp: the IEEE 1284 Device ID's command set («CMD:» / «COMMAND SET:»),
 * comma-separated, upper-case.  FALSE = no answer. */
BOOLEAN prt_usb_cmdset(const usbprt_t *p, char *out, size_t cap);
/* usblp: write `file` to the printer as it is. */
BOOLEAN prt_usb_write(const usbprt_t *p, const char *file);
/* «CMD:…» out of a 1284 Device ID string (exposed for the tests). */
BOOLEAN prt_usb_parse_cmdset(const char *devid, char *out, size_t cap);

#endif
