/*
 * USB function core — EP0 control state machine + USB 1.1 §9.4 standard
 * requests.  See usb_core.h.
 *
 * Reference: USB 1.1 spec ch. 9 (docs/ref/datasheets/USB-1.1-Spec-1998-09);
 * QEMU hw/usb/core.c + desc.c (MIT) for the shape.
 */

#include "guest/usb/usb_core.h"
#include "tools/debug/debug_printf.h"

#define SETUP_STATE_IDLE   0
#define SETUP_STATE_SETUP  1
#define SETUP_STATE_DATA   2
#define SETUP_STATE_ACK    3

static void copy_in(usb_packet_t *p, const UINT8 *src, UINT32 n)
{
    if (n > p->len) n = p->len;
    for (UINT32 i = 0; i < n; i++) p->buf[i] = src[i];
    p->actual = (UINT16)n;
}

/* ------------------------------------------------------------------ */
/* Standard requests (usb_desc_handle_control)                         */
/* ------------------------------------------------------------------ */

static int get_string(usb_func_t *f, UINT8 idx, UINT8 *data)
{
    if (idx == 0) {                         /* LANGID table: 0x0409 English (US) */
        data[0] = 4; data[1] = USB_DT_STRING; data[2] = 0x09; data[3] = 0x04;
        return 4;
    }
    if (!f->strings || idx >= f->nstrings || !f->strings[idx]) return -1;
    const char *s = f->strings[idx];
    int n = 2;
    for (; *s && n < 254; s++) { data[n++] = (UINT8)*s; data[n++] = 0; }
    data[0] = (UINT8)n; data[1] = USB_DT_STRING;
    return n;
}

static int get_descriptor(usb_func_t *f, int value, UINT8 *data)
{
    UINT8 type = (UINT8)(value >> 8), idx = (UINT8)value;
    switch (type) {
    case USB_DT_DEVICE: {
        int n = f->dev_desc[0];
        for (int i = 0; i < n; i++) data[i] = f->dev_desc[i];
        return n;
    }
    case USB_DT_CONFIG:
    case USB_DT_OTHER_SPEED_CONFIG: {
        if (idx != 0) return -1;            /* one configuration */
        /* §usb-hs — the configuration for the speed in use; OTHER_SPEED = the other one
         * (USB 2.0 §9.6.4), sent with its own type byte.  A full-speed-only device has neither. */
        BOOLEAN hs = f->dev.speed == USB_SPEED_HIGH;
        if (type == USB_DT_OTHER_SPEED_CONFIG) { if (!f->cfg_desc_hs) return -1; hs = !hs; }
        const UINT8 *c = (hs && f->cfg_desc_hs) ? f->cfg_desc_hs : f->cfg_desc;
        int n = c[2] | (c[3] << 8);
        if (n > USB_CTRL_BUF) n = USB_CTRL_BUF;
        for (int i = 0; i < n; i++) data[i] = c[i];
        data[1] = type;
        return n;
    }
    case USB_DT_DEVICE_QUALIFIER:           /* §usb-hs — a full-speed-only device STALLs it (§9.6.2) */
        if (!f->qualifier) return -1;
        for (int i = 0; i < 10; i++) data[i] = f->qualifier[i];
        return 10;
    case USB_DT_STRING:
        return get_string(f, idx, data);
    default:
        return -1;
    }
}

/* Returns the IN length, 0 for a no-data request, −1 = not handled here. */
static int std_control(usb_func_t *f, int request, int value, int index, UINT8 *data)
{
    switch (request) {
    case DeviceOutRequest | USB_REQ_SET_ADDRESS:
        f->dev.addr = (UINT8)(value & 0x7F);
        return 0;
    case DeviceRequest | USB_REQ_GET_DESCRIPTOR:
        return get_descriptor(f, value, data);
    case DeviceRequest | USB_REQ_GET_CONFIGURATION:
        data[0] = f->configuration;
        return 1;
    case DeviceOutRequest | USB_REQ_SET_CONFIGURATION: {
        UINT8 v = (UINT8)value;
        if (v != 0 && v != f->cfg_desc[5]) return -1;   /* bConfigurationValue */
        f->configuration = v;
        f->halt_in = f->halt_out = 0;                   /* §9.4.5: endpoints reset */
        if (f->on_config) f->on_config(f, v);
        return 0;
    }
    case DeviceRequest | USB_REQ_GET_STATUS:
        data[0] = (UINT8)(((f->cfg_desc[7] & 0x40) ? 1 << USB_DEVICE_SELF_POWERED : 0)
                        | (f->remote_wakeup ? 1 << USB_DEVICE_REMOTE_WAKEUP : 0));
        data[1] = 0;
        return 2;
    case DeviceOutRequest | USB_REQ_CLEAR_FEATURE:
        if (value != USB_DEVICE_REMOTE_WAKEUP) return -1;
        f->remote_wakeup = 0;
        return 0;
    case DeviceOutRequest | USB_REQ_SET_FEATURE:
        if (value != USB_DEVICE_REMOTE_WAKEUP) return -1;
        f->remote_wakeup = 1;
        return 0;
    case InterfaceRequest | USB_REQ_GET_STATUS:
        data[0] = data[1] = 0;
        return 2;
    case InterfaceRequest | USB_REQ_GET_INTERFACE:
        data[0] = 0;                        /* no alternate settings */
        return 1;
    case InterfaceOutRequest | USB_REQ_SET_INTERFACE:
        return value == 0 ? 0 : -1;
    case EndpointRequest | USB_REQ_GET_STATUS: {
        UINT8 ep = (UINT8)(index & 0x0F);
        UINT16 m = (index & 0x80) ? f->halt_in : f->halt_out;
        data[0] = (UINT8)((m >> ep) & 1); data[1] = 0;
        return 2;
    }
    case EndpointOutRequest | USB_REQ_CLEAR_FEATURE:
    case EndpointOutRequest | USB_REQ_SET_FEATURE: {
        if (value != USB_ENDPOINT_HALT) return -1;
        UINT8 ep = (UINT8)(index & 0x0F);
        UINT16 *m = (index & 0x80) ? &f->halt_in : &f->halt_out;
        if ((request & 0xFF) == USB_REQ_SET_FEATURE) *m |= (UINT16)(1u << ep);
        else                                          *m &= (UINT16)~(1u << ep);
        return 0;
    }
    default:
        return -2;                          /* not a standard request we know */
    }
}

static int handle_control(usb_func_t *f, int request, int value, int index, int length, UINT8 *data)
{
    int r = std_control(f, request, value, index, data);
    if (r != -2) return r;
    return f->handle_control ? f->handle_control(f, request, value, index, length, data) : -1;
}

/* ------------------------------------------------------------------ */
/* EP0 state machine (QEMU core.c do_token_*)                          */
/* ------------------------------------------------------------------ */

static void setup_fields(const usb_func_t *f, int *request, int *value, int *index)
{
    *request = (f->setup_buf[0] << 8) | f->setup_buf[1];
    *value   = (f->setup_buf[3] << 8) | f->setup_buf[2];
    *index   = (f->setup_buf[5] << 8) | f->setup_buf[4];
}

static void do_token_setup(usb_func_t *f, usb_packet_t *p)
{
    if (p->len != 8) { p->status = USB_RET_STALL; return; }
    for (int i = 0; i < 8; i++) f->setup_buf[i] = p->buf[i];
    f->setup_index = 0;
    UINT32 setup_len = (UINT32)(f->setup_buf[7] << 8 | f->setup_buf[6]);
    if (setup_len > USB_CTRL_BUF) { p->status = USB_RET_STALL; return; }
    f->setup_len = (UINT16)setup_len;

    int request, value, index;
    setup_fields(f, &request, &value, &index);
    debug_printf(DBG_CLS_USB, "[%a@%d] SETUP req=%x val=%x idx=%x len=%d\n", f->name, (INT64)f->dev.addr,
                 (UINT64)request, (UINT64)value, (UINT64)index, (INT64)f->setup_len);
    if (f->setup_buf[0] & USB_DIR_IN) {
        int r = handle_control(f, request, value, index, f->setup_len, f->data_buf);
        if (r < 0) { f->setup_state = SETUP_STATE_IDLE; p->status = USB_RET_STALL; return; }
        if ((UINT32)r < f->setup_len) f->setup_len = (UINT16)r;
        f->setup_state = SETUP_STATE_DATA;
    } else {
        f->setup_state = f->setup_len == 0 ? SETUP_STATE_ACK : SETUP_STATE_DATA;
    }
    p->actual = 8;
}

static void do_token_in(usb_func_t *f, usb_packet_t *p)
{
    int request, value, index;
    setup_fields(f, &request, &value, &index);
    switch (f->setup_state) {
    case SETUP_STATE_ACK:                   /* status stage of an OUT request */
        if (!(f->setup_buf[0] & USB_DIR_IN)) {
            int r = handle_control(f, request, value, index, f->setup_len, f->data_buf);
            f->setup_state = SETUP_STATE_IDLE;
            if (r < 0) { p->status = USB_RET_STALL; return; }
            p->actual = 0;
        }
        break;
    case SETUP_STATE_DATA:
        if (f->setup_buf[0] & USB_DIR_IN) {
            copy_in(p, f->data_buf + f->setup_index, (UINT32)(f->setup_len - f->setup_index));
            f->setup_index = (UINT16)(f->setup_index + p->actual);
            if (f->setup_index >= f->setup_len) f->setup_state = SETUP_STATE_ACK;
            return;
        }
        f->setup_state = SETUP_STATE_IDLE;
        p->status = USB_RET_STALL;
        break;
    default:
        p->status = USB_RET_STALL;
    }
}

static void do_token_out(usb_func_t *f, usb_packet_t *p)
{
    switch (f->setup_state) {
    case SETUP_STATE_ACK:
        if (f->setup_buf[0] & USB_DIR_IN) f->setup_state = SETUP_STATE_IDLE;  /* status of an IN request */
        break;                              /* else: extra OUT ignored */
    case SETUP_STATE_DATA:
        if (!(f->setup_buf[0] & USB_DIR_IN)) {
            UINT32 n = (UINT32)(f->setup_len - f->setup_index);
            if (n > p->len) n = p->len;
            for (UINT32 i = 0; i < n; i++) f->data_buf[f->setup_index + i] = p->buf[i];
            f->setup_index = (UINT16)(f->setup_index + n);
            if (f->setup_index >= f->setup_len) f->setup_state = SETUP_STATE_ACK;
            return;
        }
        f->setup_state = SETUP_STATE_IDLE;
        p->status = USB_RET_STALL;
        break;
    default:
        p->status = USB_RET_STALL;
    }
}

static void usb_func_handle_packet(usb_device_t *d, usb_packet_t *p)
{
    usb_func_t *f = (usb_func_t *)d;
    p->status = USB_RET_SUCCESS;
    p->actual = 0;
    if (p->ep == 0) {
        switch (p->pid) {
        case USB_TOKEN_SETUP: do_token_setup(f, p); break;
        case USB_TOKEN_IN:    do_token_in(f, p);    break;
        case USB_TOKEN_OUT:   do_token_out(f, p);   break;
        default:              p->status = USB_RET_STALL; break;
        }
        return;
    }
    /* Data pipes: only in the Configured state (§9.1.1), and a halted
     * endpoint answers STALL until CLEAR_FEATURE(ENDPOINT_HALT). */
    UINT16 halt = p->pid == USB_TOKEN_IN ? f->halt_in : f->halt_out;
    if (!f->configuration || ((halt >> p->ep) & 1) || !f->handle_data) {
        p->status = USB_RET_STALL;
        return;
    }
    f->handle_data(f, p);
}

static void usb_func_reset(usb_device_t *d)
{
    usb_func_t *f = (usb_func_t *)d;
    f->dev.addr = 0;                        /* §9.1.1: Default state */
    f->configuration = 0;
    f->remote_wakeup = 0;
    f->halt_in = f->halt_out = 0;
    f->setup_state = SETUP_STATE_IDLE;
    if (f->on_reset) f->on_reset(f);
}

void usb_func_init(usb_func_t *f, UINT8 speed)
{
    f->dev.speed = speed;
    f->dev.handle_packet = usb_func_handle_packet;
    f->dev.reset = usb_func_reset;
    f->dev.opaque = f;
    usb_func_reset(&f->dev);
}

/* ------------------------------------------------------------------ */
/* Snapshot                                                            */
/* ------------------------------------------------------------------ */
/* §usb-snap (U6) — the EP0 machine travels whole: a control transfer caught
 * between its stages (SETUP taken, DATA half sent, STATUS not yet) resumes
 * where it was, with the reply bytes or the OUT bytes collected so far.  The
 * data buffer is carried in full (USB_CTRL_BUF) so the layout is fixed.
 *
 * A USB_FUNC_SNAP_BYTES_V1 payload (U3–U5) had no EP0 machine: the load puts
 * the pipe back to idle, and the driver's next token on it is STALLed. */
void usb_func_snap_save(const usb_func_t *f, UINT8 *o)
{
    for (int i = 0; i < USB_FUNC_SNAP_BYTES_V1; i++) o[i] = 0;
    o[0] = f->dev.addr;
    o[1] = f->configuration;
    o[2] = f->remote_wakeup;
    o[3] = (UINT8)f->halt_in;  o[4] = (UINT8)(f->halt_in >> 8);
    o[5] = (UINT8)f->halt_out; o[6] = (UINT8)(f->halt_out >> 8);
    o[7]  = f->setup_state;
    o[8]  = (UINT8)f->setup_len;   o[9]  = (UINT8)(f->setup_len >> 8);
    o[10] = (UINT8)f->setup_index; o[11] = (UINT8)(f->setup_index >> 8);
    for (int i = 0; i < 8; i++) o[12 + i] = f->setup_buf[i];
    for (int i = 0; i < USB_CTRL_BUF; i++) o[USB_FUNC_SNAP_BYTES_V1 + i] = f->data_buf[i];
}

void usb_func_snap_load(usb_func_t *f, const UINT8 *in, BOOLEAN v1)
{
    f->dev.addr = in[0];
    f->configuration = in[1];
    f->remote_wakeup = in[2];
    f->halt_in  = (UINT16)(in[3] | in[4] << 8);
    f->halt_out = (UINT16)(in[5] | in[6] << 8);
    f->setup_state = SETUP_STATE_IDLE;
    f->setup_len = f->setup_index = 0;
    if (v1) return;
    UINT16 len = (UINT16)(in[8]  | in[9]  << 8);
    UINT16 idx = (UINT16)(in[10] | in[11] << 8);
    if (in[7] > SETUP_STATE_ACK || len > USB_CTRL_BUF || idx > len) return;   /* damaged: idle */
    f->setup_state = in[7];
    f->setup_len = len; f->setup_index = idx;
    for (int i = 0; i < 8; i++) f->setup_buf[i] = in[12 + i];
    for (int i = 0; i < USB_CTRL_BUF; i++) f->data_buf[i] = in[USB_FUNC_SNAP_BYTES_V1 + i];
}
