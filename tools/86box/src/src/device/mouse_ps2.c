/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Implementation of PS/2 series Mouse devices.
 *
 * Authors: Miran Grca, <mgrca8@gmail.com>
 *
 *          Copyright 2023-2025 Miran Grca.
 */
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <wchar.h>
#define HAVE_STDARG_H
#include <86box/86box.h>
#include <86box/device.h>
#include <86box/keyboard.h>
#include <86box/mouse.h>
#include <86box/plat.h>
#include <86box/plat_unused.h>

enum {
    MODE_STREAM,
    MODE_REMOTE,
    MODE_ECHO
};

#define FLAG_HWHL          0x800  /* Report horizontal wheel movements. */
#define FLAG_EXPLORER_HWHL 0x400  /* Has tilt-wheel/horizontal scroll wheel */
#define FLAG_EXPLORER      0x200  /* Has 5 buttons */
#define FLAG_5BTN          0x100  /* using Intellimouse Optical mode */
#define FLAG_INTELLI        0x80  /* device is IntelliMouse */
#define FLAG_INTMODE        0x40  /* using Intellimouse mode */
#define FLAG_SCALED         0x20  /* enable delta scaling */
#define FLAG_ENABLED        0x10  /* dev is enabled for use */
#define FLAG_CTRLDAT        0x08  /* ctrl or data mode */

#define FIFO_SIZE      16

int mouse_scan = 0;

#ifdef ENABLE_MOUSE_PS2_LOG
int mouse_ps2_do_log = ENABLE_MOUSE_PS2_LOG;

static void
mouse_ps2_log(const char *fmt, ...)
{
    va_list ap;

    if (mouse_ps2_do_log) {
        va_start(ap, fmt);
        pclog_ex(fmt, ap);
        va_end(ap);
    }
}
#else
#    define mouse_ps2_log(fmt, ...)
#endif

void
mouse_clear_data(void *priv)
{
    atkbc_dev_t *dev = (atkbc_dev_t *) priv;

    dev->flags &= ~FLAG_CTRLDAT;
}

static void
ps2_report_coordinates(atkbc_dev_t *dev, int main)
{
    uint8_t buff[3] = { 0x08, 0x00, 0x00 };
    int delta_x;
    int delta_y;
    int overflow_x;
    int overflow_y;
    int b = mouse_get_buttons_ex();
    int delta_z;
    int delta_w;

    mouse_subtract_coords(&delta_x, &delta_y, &overflow_x, &overflow_y,
                          -256, 255, 1, 0);

    if (dev->flags & FLAG_5BTN)
        mouse_subtract_z(&delta_z, -32, 31, 1);
    else
        mouse_subtract_z(&delta_z, -8, 7, 1);
    mouse_subtract_w(&delta_w, -1, 1, 0);

    buff[0] |= (overflow_y << 7) | (overflow_x << 6) |
              ((delta_y & 0x0100) >> 3) | ((delta_x & 0x0100) >> 4) |
              (b & ((dev->flags & FLAG_INTELLI) ? 0x07 : 0x03));
    buff[1] = (delta_x & 0x00ff);
    buff[2] = (delta_y & 0x00ff);

    /* OS-Adapter: 게스트가 «실제로 받는» 3 바이트.  마우스가 이상할 때 물어야 할
     * 것은 호스트 델타가 아니라 이것이다 — 부호 비트·오버플로 비트가 여기서
     * 정해지고, 드라이버가 벽에 붙는 증상은 대개 그 두 비트 이야기다.
     * OSA86_MOUSELOG=1 로 켠다. */
    {
        static int mlog = -1;
        if (mlog < 0) {
            const char *e = getenv("OSA86_MOUSELOG");
            mlog = (e && *e && *e != '0') ? 1 : 0;
        }
        if (mlog) {
            pclog("[osa_mouse] dx=%d dy=%d ovf=%d/%d -> %02X %02X %02X "
                  "(mode=%d flags=%04X scan=%d)\n",
                  delta_x, delta_y, overflow_x, overflow_y,
                  buff[0], buff[1], buff[2], dev->mode, dev->flags, mouse_scan);
            fflush(stdout);
        }
    }

    kbc_at_dev_queue_add(dev, buff[0], main);
    kbc_at_dev_queue_add(dev, buff[1], main);
    kbc_at_dev_queue_add(dev, buff[2], main);
    if (dev->flags & FLAG_INTMODE) {
        delta_z &= (dev->flags & FLAG_HWHL) ? 0x3f : 0x0f;

        if (dev->flags & FLAG_5BTN) {
            if ((dev->flags & FLAG_HWHL) && (delta_z || delta_w))
            {
                if (delta_w) {
                    delta_z = delta_w;
                    delta_z &= 0x3f;
                    delta_z |= 0x40;
                } else {
                    delta_z &= 0x3f;
                    delta_z |= 0x80;
                }
            }
            else if (b & 8)
                delta_z |= 0x10;
            if (b & 16)
                delta_z |= 0x20;
        } else {
            /* The wheel coordinate is sign-extended. */
            if (delta_z & 0x08)
                delta_z |= 0xf0;
        }
        kbc_at_dev_queue_add(dev, delta_z, main);
    }
}

static void
ps2_set_defaults(atkbc_dev_t *dev)
{
    dev->mode = MODE_STREAM;
    dev->rate = 100;
    mouse_set_sample_rate(100.0);
    dev->resolution = 2;
    dev->flags &= 0x688;
    mouse_scan = 0;
}

static void
ps2_bat(void *priv)
{
    atkbc_dev_t *dev = (atkbc_dev_t *) priv;

    ps2_set_defaults(dev);

    kbc_at_dev_queue_add(dev, 0xaa, 0);
    kbc_at_dev_queue_add(dev, 0x00, 0);
}

static void
ps2_write(void *priv)
{
    atkbc_dev_t *dev = (atkbc_dev_t *) priv;
    int b;
    uint8_t  temp;
    uint8_t  val;
    static uint8_t last_data[6] = { 0x00 };

    if (dev->port == NULL)
        return;

    val = dev->port->dat;

    dev->state = DEV_STATE_MAIN_OUT;

    if (dev->flags & FLAG_CTRLDAT) {
        dev->flags &= ~FLAG_CTRLDAT;

        if (val == 0xff)
            kbc_at_dev_reset(dev, 1);
        else  switch (dev->command) {
            case 0xe8: /* set mouse resolution */
                dev->resolution = val;
                kbc_at_dev_queue_add(dev, 0xfa, 0);
                mouse_ps2_log("%s: Set mouse resolution [%02X]\n", dev->name, val);
                break;

            case 0xf3: /* set sample rate */
                dev->rate = val;
                mouse_set_sample_rate((double) val);
                kbc_at_dev_queue_add(dev, 0xfa, 0); /* Command response */
                mouse_ps2_log("%s: Set sample rate [%02X]\n", dev->name, val);
                break;

            default:
                kbc_at_dev_queue_add(dev, 0xfc, 0);
        }
    } else {
        dev->command = val;

        switch (dev->command) {
            case 0xe6: /* set scaling to 1:1 */
                mouse_ps2_log("%s: Set scaling to 1:1\n", dev->name);
                dev->flags &= ~FLAG_SCALED;
                kbc_at_dev_queue_add(dev, 0xfa, 0);
                break;

            case 0xe7: /* set scaling to 2:1 */
                mouse_ps2_log("%s: Set scaling to 2:1\n", dev->name);
                dev->flags |= FLAG_SCALED;
                kbc_at_dev_queue_add(dev, 0xfa, 0);
                break;

            case 0xe8: /* set mouse resolution */
                mouse_ps2_log("%s: Set mouse resolution\n", dev->name);
                dev->flags |= FLAG_CTRLDAT;
                kbc_at_dev_queue_add(dev, 0xfa, 0);
                dev->state = DEV_STATE_MAIN_WANT_IN;
                break;

            case 0xe9: /* status request */
                mouse_ps2_log("%s: Status request\n", dev->name);
                b = mouse_get_buttons_ex();
                kbc_at_dev_queue_add(dev, 0xfa, 0);
                temp = (dev->flags & 0x20);
                if (mouse_scan)
                    temp |= FLAG_ENABLED;
                if (b & 1)
                    temp |= 4;
                if (b & 2)
                    temp |= 1;
                if ((b & 4) && (dev->flags & FLAG_INTELLI))
                    temp |= 2;
                kbc_at_dev_queue_add(dev, temp, 0);
                kbc_at_dev_queue_add(dev, dev->resolution, 0);
                kbc_at_dev_queue_add(dev, dev->rate, 0);
                break;

            case 0xea: /* set stream */
                mouse_ps2_log("%s: Set stream\n", dev->name);
                dev->flags &= ~FLAG_CTRLDAT;
                dev->mode = MODE_STREAM;
                mouse_scan = 1;
                kbc_at_dev_queue_add(dev, 0xfa, 0); /* ACK for command byte */
                break;

            case 0xeb: /* Get mouse data */
                mouse_ps2_log("%s: Get mouse data\n", dev->name);
                kbc_at_dev_queue_add(dev, 0xfa, 0);

                ps2_report_coordinates(dev, 0);
                break;

            case 0xf0: /* set remote */
                mouse_ps2_log("%s: Set remote\n", dev->name);
                dev->flags &= ~FLAG_CTRLDAT;
                dev->mode = MODE_REMOTE;
                mouse_scan = 1;
                kbc_at_dev_queue_add(dev, 0xfa, 0); /* ACK for command byte */
                break;

            case 0xf2: /* read ID */
                mouse_ps2_log("%s: Read ID\n", dev->name);
                kbc_at_dev_queue_add(dev, 0xfa, 0);
                if (dev->flags & FLAG_INTMODE)
                    kbc_at_dev_queue_add(dev, (dev->flags & FLAG_5BTN) ? 0x04 : 0x03, 0);
                else
                    kbc_at_dev_queue_add(dev, 0x00, 0);
                break;

            case 0xf3: /* set sample rate */
                mouse_ps2_log("%s: Set sample rate\n", dev->name);
                dev->flags |= FLAG_CTRLDAT;
                kbc_at_dev_queue_add(dev, 0xfa, 0); /* ACK for command byte */
                dev->state = DEV_STATE_MAIN_WANT_IN;
                break;

            case 0xf4: /* enable */
                mouse_ps2_log("%s: Enable\n", dev->name);
                mouse_scan = 1;
                kbc_at_dev_queue_add(dev, 0xfa, 0);
                break;

            case 0xf5: /* disable */
                mouse_ps2_log("%s: Disable\n", dev->name);
                mouse_scan = 0;
                kbc_at_dev_queue_add(dev, 0xfa, 0);
                break;

            case 0xf6: /* set defaults */
                mouse_ps2_log("%s: Set defaults\n", dev->name);
                ps2_set_defaults(dev);
                kbc_at_dev_queue_add(dev, 0xfa, 0);
                break;

            case 0xff: /* reset */
                mouse_ps2_log("%s: Reset\n", dev->name);
                kbc_at_dev_reset(dev, 1);
                break;

            default:
                mouse_ps2_log("%s: Bad command: %02X\n", dev->name, val);
                kbc_at_dev_queue_add(dev, 0xfe, 0);
        }
    }

    if (dev->flags & FLAG_INTELLI) {
        for (temp = 0; temp < 5; temp++)
            last_data[temp] = last_data[temp + 1];

        last_data[5] = val;

        if ((last_data[0] == 0xf3) && (last_data[1] == 0xc8) &&
            (last_data[2] == 0xf3) && (last_data[3] == 0x64) &&
            (last_data[4] == 0xf3) && (last_data[5] == 0x50))
            dev->flags |= FLAG_INTMODE;

        if ((dev->flags & FLAG_EXPLORER) && (dev->flags & FLAG_INTMODE) &&
            (last_data[0] == 0xf3) && (last_data[1] == 0xc8) &&
            (last_data[2] == 0xf3) && (last_data[3] == 0xc8) &&
            (last_data[4] == 0xf3) && (last_data[5] == 0x50))
            dev->flags |= FLAG_5BTN;

        if ((dev->flags & FLAG_5BTN) && (dev->flags & FLAG_EXPLORER_HWHL) &&
            (last_data[0] == 0xf3) && (last_data[1] == 0xc8) &&
            (last_data[2] == 0xf3) && (last_data[3] == 0x50) &&
            (last_data[4] == 0xf3) && (last_data[5] == 0x28))
            dev->flags |= FLAG_HWHL;

    }
}

static int
ps2_poll(void *priv)
{
    atkbc_dev_t *dev = (atkbc_dev_t *) priv;
    int packet_size = (dev->flags & FLAG_INTMODE) ? 4 : 3;

    int cond = (mouse_capture || (video_fullscreen && !fullscreen_ui_visible)) && mouse_scan && (dev->mode == MODE_STREAM) &&
               mouse_state_changed() && (kbc_at_dev_queue_pos(dev, 1) < (FIFO_SIZE - packet_size));

    if (cond)
        ps2_report_coordinates(dev, 1);

    return !cond;
}

/*
 * Initialize the device for use by the user.
 *
 * We also get called from the various machines.
 */
void *
mouse_ps2_init(const device_t *info)
{
    atkbc_dev_t *dev = kbc_at_dev_init(DEV_AUX);
    int      i;

    if (info->local & MOUSE_TYPE_QPORT)
        device_context(&mouse_upc_standalone_device);

    dev->name = info->name;
    dev->type = info->local;

    dev->mode = MODE_STREAM;
    i         = device_get_config_int("buttons");
    if (i > 2)
        dev->flags |= FLAG_INTELLI;
    if (i > 4)
        dev->flags |= FLAG_EXPLORER;
    if (i > 5)
        dev->flags |= FLAG_EXPLORER_HWHL;

    mouse_ps2_log("%s: buttons=%d\n", dev->name, i);

    /* Tell them how many buttons we have. */
    mouse_set_buttons(i);

    dev->process_cmd = ps2_write;
    dev->execute_bat = ps2_bat;

    dev->scan        = &mouse_scan;

    dev->fifo_mask   = FIFO_SIZE - 1;

    if (dev->port != NULL)
        kbc_at_dev_reset(dev, 0);

    mouse_set_poll(ps2_poll, dev);

    if (info->local & MOUSE_TYPE_QPORT)
        device_context_restore();

    /* Return our private data to the I/O layer. */
    return dev;
}

static void
ps2_close(void *priv)
{
    atkbc_dev_t *dev = (atkbc_dev_t *) priv;

    free(dev);
}

static const device_config_t ps2_config[] = {
  // clang-format off
    {
        .name           = "buttons",
        .description    = "Buttons",
        .type           = CONFIG_SELECTION,
        .default_string = NULL,
        .default_int    = 2,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = {
            { .description = "Two",             .value = 2 },
            { .description = "Three",           .value = 3 },
            { .description = "Wheel",           .value = 4 },
            { .description = "Five + Wheel",    .value = 5 },
            { .description = "Five + 2 Wheels", .value = 6 },
            { .description = ""                              }
        },
        .bios           = { { 0 } }
    },
    {
        .name = "", .description = "", .type = CONFIG_END
    }
  // clang-format on
};

const device_t mouse_ps2_device = {
    .name          = "PS/2 Mouse",
    .internal_name = "ps2",
    .flags         = DEVICE_PS2_KBC,
    .local         = MOUSE_TYPE_PS2,
    .init          = mouse_ps2_init,
    .close         = ps2_close,
    .reset         = NULL,
    .available     = NULL,
    .speed_changed = NULL,
    .force_redraw  = NULL,
    .config        = ps2_config
};

/* ================================================================== */
/* OS-Adapter osa_snap — PS/2 마우스 장치 상태                          */
/*                                                                     */
/* i8042 교환 페이로드(정본 = OS-Adapter/src/guest/kbd/i8042.c          */
/* i8042_snap_v1_t)의 마우스 절반.  컨트롤러 절반은 kbc_at.c 에 있다.   */
/* 여기 있는 이유는 osa_snap.h 의 osa_ps2_mouse_t 주석 참조 — 이 상태의 */
/* 원장이 전부 이 파일의 file-static FLAG_ / MODE_ 상수 뒤에 있다.      */
/* ================================================================== */
#include <86box/osa_snap.h>

void
osa_snap_ps2_mouse_save(void *priv, osa_ps2_mouse_t *m)
{
    const atkbc_dev_t *dev = (const atkbc_dev_t *) priv;

    memset(m, 0, sizeof(*m));
    if (dev == NULL)
        return;

    m->sample_rate = dev->rate;
    /* 0xE8 파라미터는 raw 코드 0..3 = 1/2/4/8 counts-per-mm. */
    m->resolution_cpmm = (uint8_t) (1u << (dev->resolution & 0x03));
    m->scaling         = (uint8_t) ((dev->flags & FLAG_SCALED) ? 2 : 1);
    m->im_mode         = (uint8_t) ((dev->flags & FLAG_INTMODE) != 0);
    /* 데이터 리포팅은 장치 플래그가 아니라 전역 스캔 플래그다.  dev->scan 이
     * 그 전역을 가리키므로 여기서 읽는다(값을 베끼지 않는다). */
    m->enable = (uint8_t) ((dev->scan != NULL) && *dev->scan);

    switch (dev->mode) {
        case MODE_REMOTE:
            m->mode = OSA_PS2_MODE_REMOTE;
            break;
        case MODE_ECHO:
            m->mode = OSA_PS2_MODE_WRAP;
            break;
        default:
            m->mode = OSA_PS2_MODE_STREAM;
            break;
    }

    /* dev->command 는 «마지막 명령» 이라 끈적하다.  파라미터를 실제로
     * 기다리는 상태는 FLAG_CTRLDAT 가 든다 — 그 게이트를 통과할 때만 싣는다. */
    if (dev->flags & FLAG_CTRLDAT)
        m->expecting_param = dev->command;

    /* ★IntelliMouse 매직 노크의 진행도(우리 im_request)는 못 싣는다 —
     * 86Box 는 그것을 ps2_write() 의 함수 static last_data[6] 에 들고
     * 있어서 장치 상태로 접근할 수 없다.  0 으로 둔다: 잃는 것은 «노크
     * 중간» 이라는 한 순간뿐이고, 다음 노크가 통째로 다시 온다. */
}

void
osa_snap_ps2_mouse_load(void *priv, const osa_ps2_mouse_t *m)
{
    atkbc_dev_t *dev = (atkbc_dev_t *) priv;

    if (dev == NULL)
        return;

    dev->rate = m->sample_rate;
    mouse_set_sample_rate((double) m->sample_rate);

    /* 1/2/4/8 → raw 코드 0..3.  범위 밖이면 파워온 기본값(4 cpmm = 2). */
    switch (m->resolution_cpmm) {
        case 1:
            dev->resolution = 0;
            break;
        case 2:
            dev->resolution = 1;
            break;
        case 8:
            dev->resolution = 3;
            break;
        default:
            dev->resolution = 2;
            break;
    }

    if (m->scaling == 2)
        dev->flags |= FLAG_SCALED;
    else
        dev->flags &= ~FLAG_SCALED;

    if (m->im_mode)
        dev->flags |= FLAG_INTMODE;
    else
        dev->flags &= ~FLAG_INTMODE;

    if (dev->scan != NULL)
        *dev->scan = m->enable ? 1 : 0;

    switch (m->mode) {
        case OSA_PS2_MODE_REMOTE:
            dev->mode = MODE_REMOTE;
            break;
        case OSA_PS2_MODE_WRAP:
            dev->mode = MODE_ECHO;
            break;
        default:
            /* STREAM 과, 이쪽에 대응물이 없는 RESET(우리 파워온 값) 둘 다.
             * 86Box 의 파워온 모드가 STREAM 이므로 그리로 접는다 — 리포팅은
             * 위 enable 이 따로 잠근다. */
            dev->mode = MODE_STREAM;
            break;
    }

    if (m->expecting_param) {
        dev->command = m->expecting_param;
        dev->flags |= FLAG_CTRLDAT;
    } else
        dev->flags &= ~FLAG_CTRLDAT;
}
