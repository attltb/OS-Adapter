/*
 * input_enum.c — this computer's keyboards and mice, as the Linux input layer
 * sees them (evdev).  Devices ▶ PS/2 Configuration lists them as the host side
 * of the guest's PS/2 keyboard and mouse, and the evdev backend (host/evdev.c)
 * uses the same classification and the same rule (host_input_accept) to decide
 * which devices ALSO feed the guest — every device is always this app's input
 * (hotkeys, menus, Setup), so no choice here can lock the user out.  2026-11-18 (DESIGN-SETUP-LAYOUT.md §3.8).
 *
 * In both builds — on the SDL dev-box the list is informational (the window gets
 * whatever the desktop sends) and is usually empty, since /dev/input is not
 * readable by a desktop user.
 */

#include "guest/usb/usb_ports.h"
#include "host/input_enum.h"
#include "config/setup_cfg.h"
#include "driver/input_sink.h"

#include <fcntl.h>
#include <linux/input.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define BITS_LONG (8 * sizeof(long))
static int has_bit(const unsigned long *a, int bit)
{
    return (a[bit / BITS_LONG] >> (bit % BITS_LONG)) & 1;
}

int host_input_classify(int fd, host_input_dev_t *d)
{
    memset(d, 0, sizeof *d);
    unsigned long ev[(EV_MAX + BITS_LONG) / BITS_LONG] = { 0 };
    unsigned long key[(KEY_MAX + BITS_LONG) / BITS_LONG] = { 0 };
    if (ioctl(fd, EVIOCGBIT(0, sizeof ev), ev) < 0) return 0;
    if (has_bit(ev, EV_KEY)) {
        ioctl(fd, EVIOCGBIT(EV_KEY, sizeof key), key);
        /* a real keyboard has the letter keys; lid switches etc. don't. */
        d->is_kbd = has_bit(key, KEY_A) && has_bit(key, KEY_Z);
        d->is_pwr = has_bit(key, KEY_POWER);
        d->is_vol = has_bit(key, KEY_VOLUMEUP);   /* a USB keyboard's media keys are a node of their own («Consumer Control») */
    }
    d->is_mouse = has_bit(ev, EV_REL);
    if (d->is_mouse) {
        unsigned long rel[(REL_MAX + BITS_LONG) / BITS_LONG] = { 0 }, abs[(ABS_MAX + BITS_LONG) / BITS_LONG] = { 0 };
        ioctl(fd, EVIOCGBIT(EV_REL, sizeof rel), rel);
        ioctl(fd, EVIOCGBIT(EV_ABS, sizeof abs), abs);
        d->is_ptr = has_bit(key, BTN_LEFT) && ((has_bit(rel, REL_X) && has_bit(rel, REL_Y)) || (has_bit(abs, ABS_X) && has_bit(abs, ABS_Y)));
    }
    if (ioctl(fd, EVIOCGPHYS(sizeof d->phys - 1), d->phys) < 0) d->phys[0] = 0;
    char *part = strrchr(d->phys, '/');
    if (part && sscanf(part, "/input%d", &d->part) == 1) *part = 0; else d->phys[0] = 0;
    struct input_id id;
    memset(&id, 0, sizeof id);
    ioctl(fd, EVIOCGID, &id);
    d->is_usb = id.bustype == BUS_USB;
    char name[64] = "";
    ioctl(fd, EVIOCGNAME(sizeof name - 1), name);
    /* Identity: vendor:product:name — stable across ports and boots (the
     * event number is not), and a receiver's keyboard and mouse halves differ
     * by name. */
    snprintf(d->id, sizeof d->id, "%04x:%04x:%s", id.vendor, id.product, name);
    snprintf(d->label, sizeof d->label, "%s%s", name[0] ? name : "(unnamed)",
             d->is_usb ? " (USB)" : "");
    return d->is_kbd || d->is_mouse || d->is_pwr || d->is_vol;
}

static int all_inputs(host_input_dev_t v[32])
{
    int n = 0;
    for (int i = 0; i < 32; i++) {
        char path[32];
        snprintf(path, sizeof path, "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        if (host_input_classify(fd, &v[n])) n++;
        close(fd);
    }
    return n;
}

int host_input_devices(int mice, host_input_dev_t *out, int max)
{
    host_input_dev_t v[32];
    const int nv = all_inputs(v);
    int n = 0;
    for (int i = 0; i < nv && n < max; i++) {
        if (mice ? !v[i].is_ptr : !v[i].is_kbd) continue;
        int skip = 0;
        for (int k = 0; k < nv; k++) {
            if (k == i || !v[i].phys[0] || strcmp(v[i].phys, v[k].phys)) continue;
            /* another part of the same thing: its first one stands for it … */
            if ((mice ? v[k].is_ptr : v[k].is_kbd) && (v[k].part < v[i].part || (v[k].part == v[i].part && k < i))) skip = 1;
        }
        if (!mice && v[i].phys[0]) {
            /* … and a mouse whose keys come after it has macro keys (a receiver has the keyboard first) */
            int kbd = v[i].part, ptr = 99;
            for (int k = 0; k < nv; k++) {
                if (strcmp(v[i].phys, v[k].phys)) continue;
                if (v[k].is_kbd && v[k].part < kbd) kbd = v[k].part;
                if (v[k].is_ptr && v[k].part < ptr) ptr = v[k].part;
            }
            if (ptr < kbd) skip = 1;
        }
        for (int k = 0; k < n; k++) if (!strcmp(out[k].id, v[i].id)) skip = 1;
        if (!skip) out[n++] = v[i];
    }
    return n;
}

int host_input_label(const char *id, char *out, int cap)
{
    host_input_dev_t v[32];
    const int n = all_inputs(v);
    for (int i = 0; i < n; i++) if (!strcmp(v[i].id, id)) { snprintf(out, (size_t)cap, "%s", v[i].label); return 1; }
    return 0;
}

/* May this device feed the guest's PS/2 keyboard (role 0) / mouse (role 1)?
 *   a chosen device ("vvvv:pppp:name")   → that one only;
 *   (auto) ("")                          → every one — USB ones only when
 *                                          Main ▶ Host USB allows converting them. */
static int role_ok(const host_input_dev_t *d, int mouse, const setup_cfg_t *c)
{
    const char *want = mouse ? c->ps2_mouse_dev : c->ps2_kbd_dev;
    BOOLEAN usb_ok   = mouse ? c->usb_mouse_ps2 : c->usb_kbd_ps2;
    if (d->is_usb && !usb_ok) return 0;
    if (want[0]) return strcmp(want, d->id) == 0;
    return 1;
}

/* §in-sink — the rule itself is setup_cfg's (setup_input_sink): the guest side
 * needs the default sink too, and that file is in every build. */
UINT8 host_input_route(const host_input_dev_t *d, int mouse)
{
    if (mouse ? !d->is_mouse : !d->is_kbd) return INPUT_SINK_HOST;
    const setup_cfg_t *c = usb_ports_input_cfg(NULL);
    return c ? setup_input_sink(c, d->id, d->is_usb, mouse) : INPUT_SINK_PS2;
}

int host_input_accept(const host_input_dev_t *d)
{
    const setup_cfg_t *c = setup_cfg_get();
    /* A device that is only a power button always reaches the guest.  ★Not "has
     * KEY_POWER": an AT keyboard reports it too, and was let through by that. */
    if (!c || (d->is_pwr && !d->is_kbd && !d->is_mouse)) return 1;
    return (d->is_kbd && role_ok(d, 0, c)) || (d->is_mouse && role_ok(d, 1, c));
}

int host_input_role_ok(const host_input_dev_t *d, int mouse)
{
    const setup_cfg_t *c = setup_cfg_get();
    return c ? role_ok(d, mouse, c) : 1;
}
