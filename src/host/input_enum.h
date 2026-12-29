#ifndef HOST_INPUT_ENUM_H
#define HOST_INPUT_ENUM_H

#include <efi.h>

/* This computer's keyboards and mice (evdev) — see input_enum.c. */
typedef struct {
    char id[96];       /* "vvvv:pppp:<name>" — what SETUP.INI [input] stores */
    char label[72];    /* "<name>" (+ " (USB)") — what Setup shows */
    char phys[48];     /* the thing it is part of ("usb-0000:00:14.0-3"); "" = not known */
    int  part;         /* … and which part (its USB interface) */
    int  is_ptr;       /* a mouse to choose: moves a pointer and has a button (is_mouse = sends anything a mouse does) */
    int  is_kbd, is_mouse, is_pwr, is_vol, is_usb;
} host_input_dev_t;

int host_input_classify(int fd, host_input_dev_t *d);          /* 1 = a kbd / mouse / power button */
/* The list to choose from: one line a thing plugged in; a mouse with macro keys is a mouse only. */
int host_input_devices(int mice, host_input_dev_t *out, int max);
int host_input_label(const char *id, char *out, int cap);      /* 1 = it is here */
int host_input_role_ok(const host_input_dev_t *d, int mouse);   /* the Setup rule, no fallback */
/* Does this device also feed the guest?  (It always feeds this app's own UI.) */
int host_input_accept(const host_input_dev_t *d);
/* §in-sink — the guest keyboard (mouse = 0) / mouse (1) this device feeds:
 * INPUT_SINK_PS2 · _USB1 · _USB2 · _HOST (driver/input_sink.h). */
UINT8 host_input_route(const host_input_dev_t *d, int mouse);


#endif
