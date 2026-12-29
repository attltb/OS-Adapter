/* host/win/usb_win.h — the USB devices of a Windows computer (host/win/usbfs_win.c), free of <windows.h>. */
#ifndef OSA_USB_WIN_H
#define OSA_USB_WIN_H
struct osa_usb_dev {
    int  slot;                       /* /dev/bus/usb/001/<slot> for osa_usbfs_open */
    int  vid, pid, cfg, mbit;
    char path[32];                   /* controller + hub ports: "3a7f-2.3" */
    char serial[64], product[96];
    int  ndesc;
    unsigned char desc[4096];        /* the device descriptor, then every configuration */
    int  only_kbd;                   /* it is a keyboard and this computer has no other */
    char busy[72];                   /* why it must stay ("" = it can go) */
};
int  osa_usb_list(struct osa_usb_dev *v, int max);        /* hubs left out */
int  osa_usb_driver(void);                                /* UsbDk is installed and answers */
int  osa_usb_driver_install(char *why, unsigned cap);     /* its installer, elevated (UAC): 1 = asking */
int  osa_usb_driver_poll(char *why, unsigned cap);        /* 0 = still · 1 = there · -1 = not (why) */
int  osa_usb_watch(void (*changed)(void));                /* a device came or went (its own thread · once it is quiet) */
#endif
