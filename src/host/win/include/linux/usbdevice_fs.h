/* host/win/include — Linux usbfs as guest/usb/usb_host.c uses it, carried out by the UsbDk driver (host/win/usbfs_win.c).
 * Only what that file needs; the values are ours. */
#pragma once
#include <poll.h>
#include <sys/ioctl.h>
#include <errno.h>
#ifndef ESHUTDOWN
#define ESHUTDOWN 10058
#endif

#define USBDEVFS_URB_TYPE_ISO       0
#define USBDEVFS_URB_TYPE_INTERRUPT 1
#define USBDEVFS_URB_TYPE_CONTROL   2
#define USBDEVFS_URB_TYPE_BULK      3
#define USBDEVFS_URB_ISO_ASAP       2
struct usbdevfs_iso_packet_desc { unsigned length, actual_length, status; };
struct usbdevfs_urb {
    unsigned char type, endpoint;
    int           status;
    unsigned      flags;
    void         *buffer;
    int           buffer_length, actual_length, start_frame, number_of_packets, error_count;
    void         *usercontext;
    struct usbdevfs_iso_packet_desc iso_frame_desc[];
};
struct usbdevfs_disconnect_claim { unsigned interface, flags; char driver[256]; };
#define USBDEVFS_DISCONNECT_CLAIM_EXCEPT_DRIVER 2
struct usbdevfs_setinterface     { unsigned interface, altsetting; };
struct usbdevfs_ioctl            { int ifno, ioctl_code; void *data; };
enum { USBDEVFS_SUBMITURB = 1, USBDEVFS_REAPURBNDELAY, USBDEVFS_DISCARDURB, USBDEVFS_DISCONNECT_CLAIM, USBDEVFS_RELEASEINTERFACE,
       USBDEVFS_RESET, USBDEVFS_CONNECT, USBDEVFS_IOCTL, USBDEVFS_CLEAR_HALT, USBDEVFS_SETINTERFACE, USBDEVFS_SETCONFIGURATION };

/* A device's fd is ≥ OSA_USB_FD (host/win/fdemu.h's end below it); its poll: POLLOUT = something to reap · POLLERR = gone. */
#define OSA_USB_FD 0x50000000
int     osa_usbfs_open(const char *path);
ssize_t osa_usbfs_read(int fd, void *b, size_t n);
int     osa_usbfs_close(int fd);
int     osa_usbfs_ioctl(int fd, int req, void *arg);
int     osa_usbfs_poll(struct pollfd *f, nfds_t n, int ms);
#ifndef OSA_USBFS_IMPL
#undef  open
#undef  read
#undef  close
#undef  poll
#undef  ioctl
#define open(p, ...)     osa_usbfs_open(p)
#define read(fd, b, n)   osa_usbfs_read((fd), (b), (n))
#define close(fd)        osa_usbfs_close(fd)
#define poll(f, n, ms)   osa_usbfs_poll((f), (n), (ms))
#define ioctl(fd, r, a)  osa_usbfs_ioctl((fd), (int)(r), (void *)(uintptr_t)(a))
#endif
