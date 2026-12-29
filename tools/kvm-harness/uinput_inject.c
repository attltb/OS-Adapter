/*
 * tools/kvm-harness/uinput_inject.c — virtual keyboard for the evdev test.
 *
 * Creates a uinput keyboard named "OS_ADAPTER-test-kbd", waits <delay> seconds (for
 * the VMM to boot the guest to the prompt), then "types" <string> + Enter as real
 * EV_KEY events.  The VMM's host_evdev (run with EVDEV_ONLY=OS_ADAPTER) opens
 * only this device, so the injected keys drive the guest with no real keyboard —
 * verifying the evdev source path headlessly (no VT).  Needs root (/dev/uinput).
 *
 *   build: cc -O2 -o uinput_inject uinput_inject.c
 *   use:   see test-evdev-uinput.sh
 */
#define _GNU_SOURCE
#include <linux/uinput.h>
#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

static int g_fd;

static void emit(int type, int code, int val)
{
    struct input_event ev = {0};
    ev.type = type; ev.code = code; ev.value = val;
    if (write(g_fd, &ev, sizeof ev) != (ssize_t)sizeof ev) { /* ignore */ }
}

static void tap(int key)
{
    emit(EV_KEY, key, 1); emit(EV_SYN, SYN_REPORT, 0);
    emit(EV_KEY, key, 0); emit(EV_SYN, SYN_REPORT, 0);
    usleep(20000);                                   /* 20 ms between keys */
}

/* Linux evdev KEY_ codes are in QWERTY-row order, NOT alphabetical
 * (KEY_A=30, KEY_S=31, KEY_D=32, ...), so a..z needs an explicit table. */
static int char_to_key(char c)
{
    static const int az[26] = {
        /*a*/KEY_A,/*b*/KEY_B,/*c*/KEY_C,/*d*/KEY_D,/*e*/KEY_E,/*f*/KEY_F,
        /*g*/KEY_G,/*h*/KEY_H,/*i*/KEY_I,/*j*/KEY_J,/*k*/KEY_K,/*l*/KEY_L,
        /*m*/KEY_M,/*n*/KEY_N,/*o*/KEY_O,/*p*/KEY_P,/*q*/KEY_Q,/*r*/KEY_R,
        /*s*/KEY_S,/*t*/KEY_T,/*u*/KEY_U,/*v*/KEY_V,/*w*/KEY_W,/*x*/KEY_X,
        /*y*/KEY_Y,/*z*/KEY_Z,
    };
    if (c >= 'a' && c <= 'z') return az[c - 'a'];
    if (c >= 'A' && c <= 'Z') return az[c - 'A'];
    if (c == ' ')             return KEY_SPACE;
    if (c >= '1' && c <= '9') return KEY_1 + (c - '1');   /* digits ARE consecutive */
    if (c == '0')             return KEY_0;
    return 0;
}

int main(int argc, char **argv)
{
    int delay = argc > 1 ? atoi(argv[1]) : 12;
    const char *s = argc > 2 ? argv[2] : "dir";

    g_fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (g_fd < 0) { perror("open /dev/uinput (need root)"); return 1; }

    ioctl(g_fd, UI_SET_EVBIT, EV_KEY);
    ioctl(g_fd, UI_SET_EVBIT, EV_SYN);
    for (int k = 1; k < 128; k++) ioctl(g_fd, UI_SET_KEYBIT, k);  /* covers KEY_A..KEY_Z etc. */

    struct uinput_setup us = {0};
    us.id.bustype = BUS_USB; us.id.vendor = 0x1209; us.id.product = 0xd05;
    strcpy(us.name, "OS_ADAPTER-test-kbd");
    if (ioctl(g_fd, UI_DEV_SETUP, &us) < 0 || ioctl(g_fd, UI_DEV_CREATE) < 0) {
        perror("uinput create"); return 1;
    }
    printf("[uinput] device 'OS_ADAPTER-test-kbd' created; typing \"%s\\n\" in %ds\n", s, delay);
    fflush(stdout);

    sleep(delay);                                    /* let the guest boot to the prompt */
    for (const char *p = s; *p; p++) {
        int k = char_to_key(*p);
        if (k) tap(k);
    }
    tap(KEY_ENTER);
    printf("[uinput] typed %zu chars + Enter\n", strlen(s));
    fflush(stdout);

    sleep(2);                                        /* let the VMM drain the events */
    ioctl(g_fd, UI_DEV_DESTROY);
    close(g_fd);
    return 0;
}
