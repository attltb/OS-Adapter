/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Intel 8042 (AT keyboard controller) emulation.
 *
 * Authors: Miran Grca, <mgrca8@gmail.com>
 *          EngiNerd, <webmaster.crrc@yahoo.it>
 *
 *          Copyright 2023-2025 Miran Grca.
 *          Copyright 2023-2025 EngiNerd.
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#define HAVE_STDARG_H
#include <wchar.h>
#include <86box/86box.h>
#include <86box/plat.h>   /* dopause — «게스트가 돌고 있는가» 판정 */
#include "cpu.h"
#include "x86seg.h"
#include <86box/timer.h>
#include <86box/io.h>
#include <86box/pic.h>
#include <86box/plat_fallthrough.h>
#include <86box/plat_unused.h>
#include <86box/mem.h>
#include <86box/device.h>
#include <86box/dma.h>
#include <86box/machine.h>
#include <86box/m_at_t3100e.h>
#include <86box/fdd.h>
#include <86box/fdc.h>
#include <86box/pci.h>
#include <86box/keyboard.h>

#define STAT_PARITY        0x80
#define STAT_RTIMEOUT      0x40
#define STAT_TTIMEOUT      0x20
#define STAT_MFULL         0x20
#define STAT_UNLOCKED      0x10
#define STAT_CD            0x08
#define STAT_SYSFLAG       0x04
#define STAT_IFULL         0x02
#define STAT_OFULL         0x01

#define CCB_UNUSED         0x80
#define CCB_TRANSLATE      0x40
#define CCB_PCMODE         0x20
#define CCB_ENABLEKBD      0x10
#define CCB_IGNORELOCK     0x08
#define CCB_SYSTEM         0x04
#define CCB_ENABLEMINT     0x02
#define CCB_ENABLEKINT     0x01

#define CCB_MASK           0x68
#define MODE_MASK          0x6c

#define FLAG_CLOCK         0x01
#define FLAG_CACHE         0x02
#define FLAG_PS2           0x04

enum {
    STATE_RESET = 0,       /* KBC reset state, only accepts command AA. */
    STATE_KBC_DELAY_OUT,   /* KBC is sending one single byte. */
    STATE_KBC_AMI_OUT,     /* KBC waiting for OBF - needed for AMIKey commands that require clearing of the output byte. */
    STATE_MAIN_IBF,        /* KBC checking if the input buffer is full. */
    STATE_MAIN_KBD,        /* KBC checking if the keyboard has anything to send. */
    STATE_MAIN_AUX,        /* KBC checking if the auxiliary has anything to send. */
    STATE_MAIN_BOTH,       /* KBC checking if either device has anything to send. */
    STATE_KBC_OUT,         /* KBC is sending multiple bytes. */
    STATE_KBC_PARAM,       /* KBC wants a parameter. */
    STATE_SEND_KBD,        /* KBC is sending command to the keyboard. */
    STATE_SCAN_KBD,        /* KBC is waiting for the keyboard command response. */
    STATE_SEND_AUX,        /* KBC is sending command to the auxiliary device. */
    STATE_SCAN_AUX         /* KBC is waiting for the auxiliary command response. */
};

typedef struct atkbc_t {
    uint8_t state;
    uint8_t command;
    uint8_t command_phase;
    uint8_t status;
    uint8_t wantdata;
    uint8_t ib;
    uint8_t ob;
    uint8_t sc_or;
    uint8_t mem_addr;
    uint8_t p1;
    uint8_t p2;
    uint8_t old_p2;
    uint8_t misc_flags;
    uint8_t ami_flags;
    uint8_t key_ctrl_queue_start;
    uint8_t key_ctrl_queue_end;
    uint8_t val;
    uint8_t channel;
    uint8_t stat_hi;
    uint8_t pending;
    uint8_t irq_state;
    uint8_t do_irq;
    uint8_t is_asic;
    uint8_t is_green;
    uint8_t kblock_switch;
    uint8_t is_type2;
    uint8_t ami_revision;
    uint8_t ami_is_amikey_2;
    uint8_t ami_is_megakey;
    uint8_t award_revision;
    uint8_t chips_revision;

    uint8_t mem[0x100];

    /* Internal FIFO for the purpose of commands with multi-byte output. */
    uint8_t key_ctrl_queue[64];

    uint8_t handler_enable[2];

    uint16_t phoenix_revision;

    uint16_t base_addr[2];
    uint16_t irq[2];

    uint32_t flags;

    /* Main timers. */
    pc_timer_t kbc_poll_timer;
    pc_timer_t kbc_dev_poll_timer;

    /* P2 pulse callback timer. */
    pc_timer_t pulse_cb;

    /* Local copies of the pointers to both ports for easier swapping (AMI '5' MegaKey). */
    kbc_at_port_t     *ports[2];

    struct {
        uint8_t (*read)(uint16_t port, void *priv);
        void    (*write)(uint16_t port, uint8_t val, void *priv);
    } handlers[2];

    uint8_t (*write_cmd_data_ven)(void *priv, uint8_t val);
    uint8_t (*write_cmd_ven)(void *priv, uint8_t val);
} atkbc_t;

/* Keyboard controller ports. */
kbc_at_port_t  *kbc_at_ports[2] = { NULL, NULL };

static void (*kbc_at_do_poll)(atkbc_t *dev);

/* Non-translated to translated scan codes. */
static const uint8_t nont_to_t[256] = {
    0xff, 0x43, 0x41, 0x3f, 0x3d, 0x3b, 0x3c, 0x58,
    0x64, 0x44, 0x42, 0x40, 0x3e, 0x0f, 0x29, 0x59,
    0x65, 0x38, 0x2a, 0x70, 0x1d, 0x10, 0x02, 0x5a,
    0x66, 0x71, 0x2c, 0x1f, 0x1e, 0x11, 0x03, 0x5b,
    0x67, 0x2e, 0x2d, 0x20, 0x12, 0x05, 0x04, 0x5c,
    0x68, 0x39, 0x2f, 0x21, 0x14, 0x13, 0x06, 0x5d,
    0x69, 0x31, 0x30, 0x23, 0x22, 0x15, 0x07, 0x5e,
    0x6a, 0x72, 0x32, 0x24, 0x16, 0x08, 0x09, 0x5f,
    0x6b, 0x33, 0x25, 0x17, 0x18, 0x0b, 0x0a, 0x60,
    0x6c, 0x34, 0x35, 0x26, 0x27, 0x19, 0x0c, 0x61,
    0x6d, 0x73, 0x28, 0x74, 0x1a, 0x0d, 0x62, 0x6e,
    0x3a, 0x36, 0x1c, 0x1b, 0x75, 0x2b, 0x63, 0x76,
    0x55, 0x56, 0x77, 0x78, 0x79, 0x7a, 0x0e, 0x7b,
    0x7c, 0x4f, 0x7d, 0x4b, 0x47, 0x7e, 0x7f, 0x6f,
    0x52, 0x53, 0x50, 0x4c, 0x4d, 0x48, 0x01, 0x45,
    0x57, 0x4e, 0x51, 0x4a, 0x37, 0x49, 0x46, 0x54,
    0x80, 0x81, 0x82, 0x41, 0x54, 0x85, 0x86, 0x87,
    0x88, 0x89, 0x8a, 0x8b, 0x8c, 0x8d, 0x8e, 0x8f,
    0x90, 0x91, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97,
    0x98, 0x99, 0x9a, 0x9b, 0x9c, 0x9d, 0x9e, 0x9f,
    0xa0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
    0xa8, 0xa9, 0xaa, 0xab, 0xac, 0xad, 0xae, 0xaf,
    0xb0, 0xb1, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7,
    0xb8, 0xb9, 0xba, 0xbb, 0xbc, 0xbd, 0xbe, 0xbf,
    0xc0, 0xc1, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7,
    0xc8, 0xc9, 0xca, 0xcb, 0xcc, 0xcd, 0xce, 0xcf,
    0xd0, 0xd1, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7,
    0xd8, 0xd9, 0xda, 0xdb, 0xdc, 0xdd, 0xde, 0xdf,
    0xe0, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7,
    0xe8, 0xe9, 0xea, 0xeb, 0xec, 0xed, 0xee, 0xef,
    0xf0, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7,
    0xf8, 0xf9, 0xfa, 0xfb, 0xfc, 0xfd, 0xfe, 0xff
};

static const uint8_t multikey_vars[0x0b] = {
    0x0a,
    0x03, 0x1e, 0x27, 0x28, 0x29, 0x38, 0x39, 0x18, 0x19, 0x35
};

static uint8_t fast_reset = 0x00;

void
kbc_at_set_fast_reset(const uint8_t new_fast_reset)
{
    fast_reset = new_fast_reset;
}

#ifdef ENABLE_KBC_AT_LOG
int kbc_at_do_log = ENABLE_KBC_AT_LOG;

static void
kbc_at_log(const char *fmt, ...)
{
    va_list ap;

    if (kbc_at_do_log) {
        va_start(ap, fmt);
        pclog_ex(fmt, ap);
        va_end(ap);
    }
}
#else
#    define kbc_at_log(fmt, ...)
#endif

static void
kbc_at_queue_reset(atkbc_t *dev)
{
    dev->key_ctrl_queue_start = dev->key_ctrl_queue_end = 0;
    memset(dev->key_ctrl_queue, 0x00, sizeof(dev->key_ctrl_queue));
}

static void
kbc_at_queue_add(atkbc_t *dev, uint8_t val)
{
    kbc_at_log("ATkbc: dev->key_ctrl_queue[%02X] = %02X;\n", dev->key_ctrl_queue_end, val);
    dev->key_ctrl_queue[dev->key_ctrl_queue_end] = val;
    dev->key_ctrl_queue_end                 = (dev->key_ctrl_queue_end + 1) & 0x3f;
    dev->state = STATE_KBC_OUT;
}

static int
kbc_translate(atkbc_t *dev, uint8_t val)
{
    int      xt_mode   = (dev->mem[0x20] & 0x20) && !(dev->misc_flags & FLAG_PS2);
    /* The IBM AT keyboard controller firmware does not apply translation in XT mode. */
    int      translate = !xt_mode && ((dev->mem[0x20] & 0x40) || (dev->is_type2));
    uint8_t  kbc_ven   = dev->flags & KBC_VEN_MASK;
    int      ret       = - 1;

    /* Allow for scan code translation. */
    if (translate && (val == 0xf0)) {
        kbc_at_log("ATkbc: translate is on, F0 prefix detected\n");
        dev->sc_or = 0x80;
        return ret;
    }

    /* Skip break code if translated make code has bit 7 set. */
    if (translate && (dev->sc_or == 0x80) && (nont_to_t[val] & 0x80)) {
        kbc_at_log("ATkbc: translate is on, skipping scan code: %02X (original: F0 %02X)\n", nont_to_t[val], val);
        dev->sc_or = 0;
        return ret;
    }

    kbc_at_log("ATkbc: translate is %s, ", translate ? "on" : "off");
#ifdef ENABLE_KEYBOARD_AT_LOG
    kbc_at_log("scan code: ");
    if (translate) {
        kbc_at_log("%02X (original: ", (nont_to_t[val] | dev->sc_or));
        if (dev->sc_or == 0x80)
            kbc_at_log("F0 ");
        kbc_at_log("%02X)\n", val);
    } else
        kbc_at_log("%02X\n", val);
#endif

    ret = translate ? (nont_to_t[val] | dev->sc_or) : val;

    if (dev->sc_or == 0x80)
        dev->sc_or = 0;

    /* Test for T3100E 'Fn' key (Right Alt / Right Ctrl) */
    if ((dev != NULL) && (kbc_ven == KBC_VEN_TOSHIBA) &&
        (keyboard_recv(0x138) || keyboard_recv(0x11d)))  switch (ret) {
        case 0x4f:
            t3100e_notify_set(0x01);
            break; /* End */
        case 0x50:
            t3100e_notify_set(0x02);
            break; /* Down */
        case 0x51:
            t3100e_notify_set(0x03);
            break; /* PgDn */
        case 0x52:
            t3100e_notify_set(0x04);
            break; /* Ins */
        case 0x53:
            t3100e_notify_set(0x05);
            break; /* Del */
        case 0x54:
            t3100e_notify_set(0x06);
            break; /* SysRQ */
        case 0x45:
            t3100e_notify_set(0x07);
            break; /* NumLock */
        case 0x46:
            t3100e_notify_set(0x08);
            break; /* ScrLock */
        case 0x47:
            t3100e_notify_set(0x09);
            break; /* Home */
        case 0x48:
            t3100e_notify_set(0x0a);
            break; /* Up */
        case 0x49:
            t3100e_notify_set(0x0b);
            break; /* PgUp */
        case 0x4a:
            t3100e_notify_set(0x0c);
            break; /* Keypad - */
        case 0x4b:
            t3100e_notify_set(0x0d);
            break; /* Left */
        case 0x4c:
            t3100e_notify_set(0x0e);
            break; /* KP 5 */
        case 0x4d:
            t3100e_notify_set(0x0f);
            break; /* Right */
        default:
            break;
    }

    return ret;
}

static void
kbc_set_do_irq(atkbc_t *dev, uint8_t channel)
{
    dev->channel = channel;
    dev->do_irq  = 1;
}

static void
kbc_do_irq(atkbc_t *dev)
{
    if (dev->do_irq) {
        /* WARNING: On PS/2, all IRQ's are level-triggered, but the IBM PS/2 KBC firmware is explicitly
                    written to pulse its P2 IRQ bits, so they should be kept as as edge-triggered here. */
        if (dev->irq[0] != 0xffff)
            picint_common(1 << dev->irq[0], 0, 0, NULL);

        if (dev->irq[1] != 0xffff)
            picint_common(1 << dev->irq[1], 0, 0, NULL);

        if (dev->channel >= 2) {
            if (dev->irq[1] != 0xffff)
                picint_common(1 << dev->irq[1], 0, 1, NULL);
        } else {
            if (dev->irq[0] != 0xffff)
                picint_common(1 << dev->irq[0], 0, 1, NULL);
        }

        dev->do_irq = 0;
    }
}

/* ★OS-Adapter: OB 에 실린 바이트가 키보드 스캔코드인가(= 원장에 반영할 것인가).
 * kbc_send_to_ob 가 세우고, 게스트가 0x60 을 읽을 때 소비한다. */
static uint8_t osa_ob_is_sc = 0;
static void    osa_kbdrel_note(uint8_t sc);

static void
kbc_send_to_ob(atkbc_t *dev, uint8_t val, uint8_t channel, uint8_t stat_hi)
{
    uint8_t kbc_ven = dev->flags & KBC_VEN_MASK;
    int temp = (channel == 1) ? kbc_translate(dev, val) : ((int) val);

    if (temp == -1)
        return;

    if ((kbc_ven == KBC_VEN_AMI) || (kbc_ven == KBC_VEN_AMI_TRIGEM) ||
        (kbc_ven == KBC_VEN_HOLTEK) || (kbc_ven == KBC_VEN_UMC) ||
        (dev->misc_flags & FLAG_PS2))
        stat_hi |= ((dev->p1 & 0x80) ? 0x10 : 0x00);
    else
        stat_hi |= 0x10;

    kbc_at_log("ATkbc: Sending %02X to the output buffer on channel %i...\n", temp, channel);
    dev->status = (dev->status & ~0xf0) | STAT_OFULL | stat_hi;

    dev->do_irq = 0;

    /* WARNING: On PS/2, all IRQ's are level-triggered, but the IBM PS/2 KBC firmware is explicitly
                written to pulse its P2 IRQ bits, so they should be kept as as edge-triggered here. */
    if (dev->misc_flags & FLAG_PS2) {
        if (channel >= 2) {
            dev->status |= STAT_MFULL;

            if (dev->mem[0x20] & 0x02)
                kbc_set_do_irq(dev, channel);
        } else if (dev->mem[0x20] & 0x01)
            kbc_set_do_irq(dev, channel);
    } else if (dev->mem[0x20] & 0x01)
        /* AT KBC: IRQ 1 is level-triggered because it is tied to OBF. */
        if (dev->irq[0] != 0xffff)
            picintlevel(1 << dev->irq[0], &dev->irq_state);

    kbc_do_irq(dev);

    dev->ob = temp;
    /* ★OS-Adapter: OB 로 옮겨 실은 바이트의 출처.  게스트가 0x60 에서 읽는 순간
     * 원장(guest-held)을 갱신할지 결정한다 — kbc_at_port_1_read 참조. */
    osa_ob_is_sc = (channel == 1) && dev->ports[0] ? dev->ports[0]->osa_out_is_sc : 0;
}

static void
kbc_delay_to_ob(atkbc_t *dev, uint8_t val, uint8_t channel, uint8_t stat_hi)
{
    dev->val = val;
    dev->channel = channel;
    dev->stat_hi = stat_hi;
    dev->pending = 1;
    dev->state = STATE_KBC_DELAY_OUT;

    if (dev->is_asic && (channel == 0) && (dev->status & STAT_OFULL)) {
        /* Expedite the sending to the output buffer to prevent the wrong
           data from being accidentally read. */
        kbc_send_to_ob(dev, dev->val, dev->channel, dev->stat_hi);
        dev->state = STATE_MAIN_IBF;
        dev->pending = 0;
    }
}

static void kbc_at_process_cmd(void *priv);

static void
set_enable_kbd(atkbc_t *dev, uint8_t enable)
{
    dev->mem[0x20] &= 0xef;
    dev->mem[0x20] |= (enable ? 0x00 : 0x10);
}

static void
set_enable_aux(atkbc_t *dev, uint8_t enable)
{
    dev->mem[0x20] &= 0xdf;
    dev->mem[0x20] |= (enable ? 0x00 : 0x20);
}

static void
kbc_ibf_process(atkbc_t *dev)
{
    /* IBF set, process both commands and data. */
    dev->status &= ~STAT_IFULL;
    dev->state   = STATE_MAIN_IBF;
    if (dev->status & STAT_CD)
        kbc_at_process_cmd(dev);
    else {
        set_enable_kbd(dev, 1);
        if ((dev->ports[0] != NULL) && (dev->ports[0]->priv != NULL)) {
            dev->ports[0]->wantcmd = 1;
            dev->ports[0]->dat = dev->ib;
            dev->state         = STATE_SEND_KBD;
        } else
            kbc_delay_to_ob(dev, 0xfe, 1, 0x40);
    }
}

static void
kbc_scan_kbd_at(atkbc_t *dev)
{
    if (!(dev->mem[0x20] & 0x10)) {
        /* Both OBF and IBF clear and keyboard is enabled. */
        /* XT mode. */
        if (dev->mem[0x20] & 0x20) {
            if ((dev->ports[0] != NULL) && (dev->ports[0]->out_new != -1)) {
                kbc_send_to_ob(dev, dev->ports[0]->out_new, 1, 0x00);
                dev->ports[0]->out_new = -1;
                dev->state             = STATE_MAIN_IBF;
            } else if (dev->status & STAT_IFULL)
                kbc_ibf_process(dev);
        /* AT mode. */
        } else {
            if (dev->mem[0x2e] != 0x00)
                dev->mem[0x2e] = 0x00;
            dev->p2 &= 0xbf;
            if ((dev->ports[0] != NULL) && (dev->ports[0]->out_new != -1)) {
                /* In our case, we never have noise on the line, so we can simplify this. */
                /* Read data from the keyboard. */
                if (dev->mem[0x20] & 0x40) {
                    if ((dev->mem[0x20] & 0x08) || (dev->p1 & 0x80))
                        kbc_send_to_ob(dev, dev->ports[0]->out_new, 1, 0x00);
                    dev->mem[0x2d] = (dev->ports[0]->out_new == 0xf0) ? 0x80 : 0x00;
                } else
                    kbc_send_to_ob(dev, dev->ports[0]->out_new, 1, 0x00);
                dev->ports[0]->out_new = -1;
                dev->state             = STATE_MAIN_IBF;
            }
        }
    }
}

static void
kbc_at_poll_at(atkbc_t *dev)
{
    switch (dev->state) {
        case STATE_RESET:
            if (dev->status & STAT_IFULL) {
                dev->status = ((dev->status & 0x0f) | 0x10) & ~STAT_IFULL;
                if ((dev->status & STAT_CD) && (dev->ib == 0xaa))
                    kbc_at_process_cmd(dev);
            }
            break;
        case STATE_KBC_AMI_OUT:
            if (dev->status & STAT_OFULL)
                break;
            fallthrough;
        case STATE_MAIN_IBF:
        default:
at_main_ibf:
           if (dev->status & STAT_OFULL) {
                /* OBF set, wait until it is cleared but still process commands. */
                if ((dev->status & STAT_IFULL) && (dev->status & STAT_CD)) {
                    dev->status &= ~STAT_IFULL;
                    kbc_at_process_cmd(dev);
                }
            } else if (dev->status & STAT_IFULL)
                kbc_ibf_process(dev);
            else if (!(dev->mem[0x20] & 0x10))
                dev->state = STATE_MAIN_KBD;
            break;
        case STATE_MAIN_KBD:
        case STATE_MAIN_BOTH:
            if (dev->status & STAT_IFULL)
                kbc_ibf_process(dev);
            else {
                (void) kbc_scan_kbd_at(dev);
                dev->state = STATE_MAIN_IBF;
            }
            break;
        case STATE_KBC_DELAY_OUT:
            /* Keyboard controller command want to output a single byte. */
            kbc_at_log("ATkbc: %02X coming from channel %i with high status %02X\n", dev->val, dev->channel, dev->stat_hi);
            kbc_send_to_ob(dev, dev->val, dev->channel, dev->stat_hi);
            dev->state = STATE_MAIN_IBF;
            dev->pending = 0;
            goto at_main_ibf;
        case STATE_KBC_OUT:
            /* Keyboard controller command want to output multiple bytes. */
            if (dev->status & STAT_IFULL) {
                /* Data from host aborts dumping. */
                dev->state = STATE_MAIN_IBF;
                kbc_ibf_process(dev);
            }
            /* Do not continue dumping until OBF is clear. */
            if (!(dev->status & STAT_OFULL)) {
                kbc_at_log("ATkbc: %02X coming from channel 0\n", dev->key_ctrl_queue[dev->key_ctrl_queue_start]);
                kbc_send_to_ob(dev, dev->key_ctrl_queue[dev->key_ctrl_queue_start], 0, 0x00);
                dev->key_ctrl_queue_start = (dev->key_ctrl_queue_start + 1) & 0x3f;
                if (dev->key_ctrl_queue_start == dev->key_ctrl_queue_end)
                    dev->state = STATE_MAIN_IBF;
            }
            break;
        case STATE_KBC_PARAM:
            /* Keyboard controller command wants data, wait for said data. */
            if (dev->status & STAT_IFULL) {
                /* Command written, abort current command. */
                if (dev->status & STAT_CD)
                    dev->state = STATE_MAIN_IBF;

                dev->status &= ~STAT_IFULL;
                kbc_at_process_cmd(dev);
            }
            break;
        case STATE_SEND_KBD:
            if (!dev->ports[0]->wantcmd)
                dev->state = STATE_SCAN_KBD;
            break;
        case STATE_SCAN_KBD:
            kbc_scan_kbd_at(dev);
            break;
    }
}

/*
    Correct Procedure:
        1. Controller asks the device (keyboard or auxiliary device) for a byte.
        2. The device, unless it's in the reset or command states, sees if there's anything to give it,
           and if yes, begins the transfer.
        3. The controller checks if there is a transfer, if yes, transfers the byte and sends it to the host,
           otherwise, checks the next device, or if there is no device left to check, checks if IBF is full
           and if yes, processes it.
 */
static int
kbc_scan_kbd_ps2(atkbc_t *dev)
{
    if ((dev->ports[0] != NULL) && (dev->ports[0]->out_new != -1)) {
        kbc_at_log("ATkbc: %02X coming from channel 1\n", dev->ports[0]->out_new & 0xff);
        kbc_send_to_ob(dev, dev->ports[0]->out_new, 1, 0x00);
        dev->ports[0]->out_new = -1;
        dev->state             = STATE_MAIN_IBF;
        return 1;
    }

    return 0;
}

static int
kbc_scan_aux_ps2(atkbc_t *dev)
{
    if ((dev->ports[1] != NULL) && (dev->ports[1]->out_new != -1)) {
        kbc_at_log("ATkbc: %02X coming from channel 2\n", dev->ports[1]->out_new & 0xff);
        kbc_send_to_ob(dev, dev->ports[1]->out_new, 2, 0x00);
        dev->ports[1]->out_new = -1;
        dev->state             = STATE_MAIN_IBF;
        return 1;
    }

    return 0;
}

static void
kbc_at_poll_ps2(atkbc_t *dev)
{
    kbc_do_irq(dev);

    switch (dev->state) {
        case STATE_RESET:
            if (dev->status & STAT_IFULL) {
                dev->status = ((dev->status & 0x0f) | 0x10) & ~STAT_IFULL;
                if ((dev->status & STAT_CD) && (dev->ib == 0xaa))
                    kbc_at_process_cmd(dev);
            }
            break;
        case STATE_KBC_AMI_OUT:
            if (dev->status & STAT_OFULL)
                break;
            fallthrough;
        case STATE_MAIN_IBF:
        default:
            if (dev->status & STAT_IFULL)
                kbc_ibf_process(dev);
            else if (!(dev->status & STAT_OFULL)) {
                if (dev->mem[0x20] & 0x20) {
                    if (!(dev->mem[0x20] & 0x10)) {
                        dev->p2 &= 0xbf;
                        dev->state = STATE_MAIN_KBD;
                    }
                } else {
                    dev->p2 &= 0xf7;
                    if (dev->mem[0x20] & 0x10)
                        dev->state = STATE_MAIN_AUX;
                    else {
                        dev->p2 &= 0xbf;
                        dev->state = STATE_MAIN_BOTH;
                    }
                }
            }
            break;
        case STATE_MAIN_KBD:
            if (dev->status & STAT_IFULL)
                kbc_ibf_process(dev);
            else {
                (void) kbc_scan_kbd_ps2(dev);
                dev->state = STATE_MAIN_IBF;
            }
            break;
        case STATE_MAIN_AUX:
            if (dev->status & STAT_IFULL)
                kbc_ibf_process(dev);
            else {
                (void) kbc_scan_aux_ps2(dev);
                dev->state = STATE_MAIN_IBF;
            }
            break;
        case STATE_MAIN_BOTH:
            if (kbc_scan_kbd_ps2(dev))
                dev->state = STATE_MAIN_IBF;
            else
                dev->state = STATE_MAIN_AUX;
            break;
        case STATE_KBC_DELAY_OUT:
            /* Keyboard controller command want to output a single byte. */
            kbc_at_log("ATkbc: %02X coming from channel %i with high status %02X\n", dev->val, dev->channel, dev->stat_hi);
            kbc_send_to_ob(dev, dev->val, dev->channel, dev->stat_hi);
            dev->state = STATE_MAIN_IBF;
            dev->pending = 0;
            break;
        case STATE_KBC_OUT:
            /* Keyboard controller command want to output multiple bytes. */
            if (dev->status & STAT_IFULL) {
                /* Data from host aborts dumping. */
                dev->state = STATE_MAIN_IBF;
                kbc_ibf_process(dev);
            }
            /* Do not continue dumping until OBF is clear. */
            if (!(dev->status & STAT_OFULL)) {
                kbc_at_log("ATkbc: %02X coming from channel 0\n", dev->key_ctrl_queue[dev->key_ctrl_queue_start] & 0xff);
                kbc_send_to_ob(dev, dev->key_ctrl_queue[dev->key_ctrl_queue_start], 0, 0x00);
                dev->key_ctrl_queue_start = (dev->key_ctrl_queue_start + 1) & 0x3f;
                if (dev->key_ctrl_queue_start == dev->key_ctrl_queue_end)
                    dev->state = STATE_MAIN_IBF;
            }
            break;
        case STATE_KBC_PARAM:
            /* Keyboard controller command wants data, wait for said data. */
            if (dev->status & STAT_IFULL) {
                /* Command written, abort current command. */
                if (dev->status & STAT_CD)
                    dev->state = STATE_MAIN_IBF;

                dev->status &= ~STAT_IFULL;
                kbc_at_process_cmd(dev);
            }
            break;
        case STATE_SEND_KBD:
            if (!dev->ports[0]->wantcmd)
                dev->state = STATE_SCAN_KBD;
            break;
        case STATE_SCAN_KBD:
            (void) kbc_scan_kbd_ps2(dev);
            break;
        case STATE_SEND_AUX:
            if (!dev->ports[1]->wantcmd)
                dev->state = STATE_SCAN_AUX;
            break;
        case STATE_SCAN_AUX:
            (void) kbc_scan_aux_ps2(dev);
            break;
    }
}

static void
kbc_at_poll(void *priv)
{
    atkbc_t *dev = (atkbc_t *) priv;

    timer_advance_u64(&dev->kbc_poll_timer, (100ULL * TIMER_USEC));

    /* TODO: Implement the password security state. */
    kbc_at_do_poll(dev);
}

static void
kbc_at_dev_poll(void *priv)
{
    atkbc_t *dev = (atkbc_t *) priv;

    timer_advance_u64(&dev->kbc_dev_poll_timer, (100ULL * TIMER_USEC));

    if ((kbc_at_ports[0] != NULL) && (kbc_at_ports[0]->priv != NULL))
        kbc_at_ports[0]->poll(kbc_at_ports[0]->priv);

    if ((kbc_at_ports[1] != NULL) && (kbc_at_ports[1]->priv != NULL))
        kbc_at_ports[1]->poll(kbc_at_ports[1]->priv);
}

static void
write_p2(atkbc_t *dev, uint8_t val)
{
    uint8_t old = dev->p2;

    kbc_at_log("ATkbc: write P2: %02X (old: %02X)\n", val, dev->p2);

    uint8_t kbc_ven = dev->flags & KBC_VEN_MASK;

    /* AT, PS/2: Handle A20. */
    if ((mem_a20_key ^ val) & 0x02) { /* A20 enable change */
        mem_a20_key = val & 0x02;
        mem_a20_recalc();
        flushmmucache();
    }

    /* AT, PS/2: Handle reset. */
    /* 0 holds the CPU in the RESET state, 1 releases it. To simplify this,
       we just do everything on release. */
    /* TODO: The fast reset flag's condition should be reversed - the BCM SQ-588
             enables the flag and the CPURST on soft reset flag but expects this
             to still soft reset instead. */
    if ((fast_reset || !cpu_cpurst_on_sr) && ((old ^ val) & 0x01)) { /*Reset*/
        if (!(val & 0x01)) {  /* Pin 0 selected. */
            /* Pin 0 selected. */
            kbc_at_log("write_p2(): Pulse reset!\n");
            softresetx86(); /* Pulse reset! */
            cpu_set_edx();
            flushmmucache();
            if ((kbc_ven == KBC_VEN_ALI) ||
                (machines[machine].init == machine_at_spc7700plw_init) ||
                (machines[machine].init == machine_at_pl4600c_init))
                smbase = 0x00030000;

            /* Yes, this is a hack, but until someone gets ahold of the real PCD-2L
               and can find out what they actually did to make it boot from FFFFF0
               correctly despite A20 being gated when the CPU is reset, this will
               have to do. */
            if ((kbc_ven == KBC_VEN_SIEMENS) || (machines[machine].init == machine_at_acera1g_init))
                is486 ? loadcs(0xf000) : loadcs_2386(0xf000);
        }
    }

    /* Do this here to avoid an infinite reset loop. */
    dev->p2 = val;

    if (!fast_reset && cpu_cpurst_on_sr && ((old ^ val) & 0x01)) { /*Reset*/
        if (!(val & 0x01)) {  /* Pin 0 selected. */
            /* Pin 0 selected. */
            kbc_at_log("write_p2(): Pulse reset!\n");
            dma_reset();
            dma_set_at(1);

            device_reset_all(DEVICE_ALL);

            cpu_alt_reset = 0;

            pci_reset();

            mem_a20_alt = 0;
            mem_a20_recalc();

            flushmmucache();

            resetx86();
        }
    }
}

uint8_t
kbc_at_read_p(void *priv, uint8_t port, uint8_t mask)
{
    atkbc_t *dev = (atkbc_t *) priv;
    uint8_t *p   = (port == 2) ? &dev->p2 : &dev->p1;
    uint8_t  ret = *p & mask;

    return ret;
}

void
kbc_at_write_p(void *priv, uint8_t port, uint8_t mask, uint8_t val)
{
    atkbc_t *dev = (atkbc_t *) priv;
    uint8_t *p   = (port == 2) ? &dev->p2 : &dev->p1;

    *p = (*p & mask) | val;
}

static void
write_p2_fast_a20(atkbc_t *dev, uint8_t val)
{
    uint8_t old = dev->p2;
    kbc_at_log("ATkbc: write P2 in fast A20 mode: %02X (old: %02X)\n", val, dev->p2);

    /* AT, PS/2: Handle A20. */
    if ((old ^ val) & 0x02) { /* A20 enable change */
        mem_a20_key = val & 0x02;
        mem_a20_recalc();
        flushmmucache();
    }

    /* Do this here to avoid an infinite reset loop. */
    dev->p2 = val;
}

static void
write_cmd(atkbc_t *dev, uint8_t val)
{
    kbc_at_log("ATkbc: write command byte: %02X (old: %02X)\n", val, dev->mem[0x20]);

    /* PS/2 type 2 keyboard controllers always force the XLAT bit to 0. */
    if (dev->is_type2) {
        val &= ~CCB_TRANSLATE;
        dev->mem[0x20] &= ~CCB_TRANSLATE;
    } else if (!(dev->misc_flags & FLAG_PS2)) {
        if (val & 0x10)
            dev->mem[0x2e] = 0x01;
    }

    kbc_at_log("ATkbc: keyboard interrupt is now %s\n", (val & 0x01) ? "enabled" : "disabled");

    if (!(dev->misc_flags & FLAG_PS2)) {
        /* Update P2 to mirror the IBF and OBF bits, if active. */
        write_p2(dev, (dev->p2 & 0x0f) | ((val & 0x03) << 4) | ((val & 0x20) ? 0xc0 : 0x00));
    }

    kbc_at_log("ATkbc: Command byte now: %02X (%02X)\n", dev->mem[0x20], val);

    dev->status = (dev->status & ~STAT_SYSFLAG) | (val & STAT_SYSFLAG);
}

static void
pulse_output(atkbc_t *dev, uint8_t mask)
{
    if (mask != 0x0f) {
        dev->old_p2 = dev->p2 & ~(0xf0 | mask);
        kbc_at_log("ATkbc: pulse_output(): P2 now: %02X\n", dev->p2 & (0xf0 | mask));
        write_p2(dev, dev->p2 & (0xf0 | mask));
        timer_set_delay_u64(&dev->pulse_cb, 6ULL * TIMER_USEC);
    }
}

static void
pulse_poll(void *priv)
{
    atkbc_t *dev = (atkbc_t *) priv;

    kbc_at_log("ATkbc: pulse_poll(): P2 now: %02X\n", dev->p2 | dev->old_p2);
    write_p2(dev, dev->p2 | dev->old_p2);
}

static uint8_t
write_cmd_acer(void *priv, uint8_t val)
{
    atkbc_t *dev = (atkbc_t *) priv;
    uint8_t  ret     = 1;

    switch (val) {
        default:
            break;

        case 0xaf:
            kbc_at_log("ATkbc: ??? - appears in the probes of the real controller\n");
            kbc_delay_to_ob(dev, 0x00, 0, 0x00);
            ret = 0;
            break;
    }

    return ret;
}

static uint8_t
write_cmd_data_ami(void *priv, uint8_t val)
{
    atkbc_t *dev = (atkbc_t *) priv;

    switch (dev->command) {
        /* 0x40 - 0x5F are aliases for 0x60-0x7F */
        case 0x40 ... 0x5f:
            kbc_at_log("ATkbc: AMI - alias write to %02X\n", dev->command & 0x1f);
            dev->mem[(dev->command & 0x1f) + 0x20] = val;
            if (dev->command == 0x60)
                write_cmd(dev, val);
            return 0;

        case 0xaf: /* set extended controller RAM */
            kbc_at_log("ATkbc: AMI - set extended controller RAM\n");
            if (dev->command_phase == 1) {
                dev->mem_addr      = val;
                dev->wantdata      = 1;
                dev->state         = STATE_KBC_PARAM;
                dev->command_phase = 2;
            } else if (dev->command_phase == 2) {
                dev->mem[dev->mem_addr] = val;
                dev->command_phase      = 0;
            }
            return 0;

        case 0xc1:
            kbc_at_log("ATkbc: AMI - write %02X to P1\n", val);
            dev->p1 = val;
            return 0;

        case 0xcb: /* set keyboard mode */
            kbc_at_log("ATkbc: AMI - set keyboard mode\n");
            dev->ami_flags = val;
            dev->misc_flags &= ~FLAG_PS2;
            if (val & 0x01) {
                kbc_at_log("ATkbc: AMI: Emulate PS/2 keyboard\n");
                dev->misc_flags |= FLAG_PS2;
                kbc_at_do_poll = kbc_at_poll_ps2;
            } else {
                kbc_at_log("ATkbc: AMI: Emulate AT keyboard\n");
                kbc_at_do_poll = kbc_at_poll_at;
            }
            return 0;

        default:
            break;
    }

    return 1;
}

void
kbc_at_set_ps2(void *priv, const uint8_t ps2)
{
    atkbc_t *dev = (atkbc_t *) priv;

    dev->ami_flags = (dev->ami_flags & 0xfe) | (!!ps2);
    dev->misc_flags &= ~FLAG_PS2;
    if (ps2) {
        dev->misc_flags |= FLAG_PS2;
        kbc_at_do_poll = kbc_at_poll_ps2;
    } else
        kbc_at_do_poll = kbc_at_poll_at;

    write_cmd(dev, ~dev->mem[0x20]);
    write_cmd(dev, dev->mem[0x20]);
}

static uint8_t
write_cmd_ami(void *priv, uint8_t val)
{
    atkbc_t *dev     = (atkbc_t *) priv;
    uint8_t  kbc_ven = dev->flags & KBC_VEN_MASK;
    uint8_t  ret     = 1;
    char    *copr    = NULL;
    int      coprlen = 0;

    switch (val) {
        default:
            break;

        case 0x00 ... 0x1f:
            kbc_at_log("ATkbc: AMI - alias read from %08X\n", val);
            kbc_delay_to_ob(dev, dev->mem[val + 0x20], 0, 0x00);
            ret = 0;
            break;

        case 0x40 ... 0x5f:
            kbc_at_log("ATkbc: AMI - alias write to %08X\n", dev->command);
            dev->wantdata = 1;
            dev->state    = STATE_KBC_PARAM;
            ret = 0;
            break;

        case 0xa0: /* copyright message */
            switch (dev->ami_revision) {
                case 0x35:
                    copr    = "(C)1994 AMI";
                    coprlen = strlen(copr) + 1;
                    break;
                case 0x38:
                case 0x42: case 0x44:
                case 0x45:
                    copr    = "(C) AMERICAN MEGATRENDS INC.";
                    coprlen = strlen(copr);    /* No trailing zero. */
                    break;
                case 0x46:
                    copr    = "(C)1990 AMERICAN MEGATRENDS INC";
                    coprlen = strlen(copr) + 1;
                    break;
                case 0x48:
                    copr    = "(C)1992 AMERICAN MEGATRENDS INC";
                    coprlen = strlen(copr) + 1;
                    break;
                case 0x50: case 0x52:
                    copr    = "(C)1993 AMI";
                    coprlen = strlen(copr) + 1;
                    break;
                case 0x5a:
                    if (dev->is_green)
                        /*
                                      (   C   )   1   9   9   0       A   M   I
                           But TriGem forgot to reencrypt it.
                                                                                */
                        copr    = "\xFA\x97\xDA\xD9\xD8\xD8\xF9\xFB\xD7\x56\xD6";
                    else
                        copr    = "(C)1990 AMERICAN MEGATRENDS INC";
                    coprlen = strlen(copr) + 1;
                    break;
            }

            for (int i = 0; i < coprlen; i++)
                kbc_at_queue_add(dev, copr[i]);

            ret = 0;
            break;

        case 0xa1: /* get controller version */
            kbc_at_log("ATkbc: AMI - get controller version\n");
            kbc_delay_to_ob(dev, dev->ami_revision, 0, 0x00);
            ret = 0;
            break;

        case 0xa2: /* clear keyboard controller lines P22/P23 */
            if (!(dev->misc_flags & FLAG_PS2)) {
                kbc_at_log("ATkbc: AMI - clear KBC lines P22 and P23\n");
                write_p2(dev, dev->p2 & 0xf3);
                kbc_delay_to_ob(dev, 0x00, 0, 0x00);
                ret = 0;
            }
            break;

        case 0xa3: /* set keyboard controller lines P22/P23 */
            if (!(dev->misc_flags & FLAG_PS2)) {
                kbc_at_log("ATkbc: AMI - set KBC lines P22 and P23\n");
                write_p2(dev, dev->p2 | 0x0c);
                kbc_delay_to_ob(dev, 0x00, 0, 0x00);
                ret = 0;
            }
            break;

        case 0xa4: /* write clock = low */
            if (!(dev->misc_flags & FLAG_PS2)) {
                kbc_at_log("ATkbc: AMI - write clock = low\n");
                dev->misc_flags &= ~FLAG_CLOCK;
                ret = 0;
            }
            break;

        case 0xa5: /* write clock = high */
            if (!(dev->misc_flags & FLAG_PS2)) {
                kbc_at_log("ATkbc: AMI - write clock = high\n");
                dev->misc_flags |= FLAG_CLOCK;
                ret = 0;
            }
            break;

        case 0xa6: /* read clock */
            if (!(dev->misc_flags & FLAG_PS2)) {
                kbc_at_log("ATkbc: AMI - read clock\n");
                kbc_delay_to_ob(dev, (dev->misc_flags & FLAG_CLOCK) ? 0xff : 0x00, 0, 0x00);
                ret = 0;
            }
            break;

        case 0xa7: /* write cache bad */
            if (!(dev->misc_flags & FLAG_PS2)) {
                kbc_at_log("ATkbc: AMI - write cache bad\n");
                dev->misc_flags &= FLAG_CACHE;
                ret = 0;
            }
            break;

        case 0xa8: /* write cache good */
            if (!(dev->misc_flags & FLAG_PS2)) {
                kbc_at_log("ATkbc: AMI - write cache good\n");
                dev->misc_flags |= FLAG_CACHE;
                ret = 0;
            }
            break;

        case 0xa9: /* read cache */
            if (!(dev->misc_flags & FLAG_PS2)) {
                kbc_at_log("ATkbc: AMI - read cache\n");
                kbc_delay_to_ob(dev, (dev->misc_flags & FLAG_CACHE) ? 0xff : 0x00, 0, 0x00);
                ret = 0;
            }
            break;

        case 0xaf: /* set extended controller RAM */
            if ((kbc_ven != KBC_VEN_SIEMENS) && (kbc_ven != KBC_VEN_ALI)) {
                if (dev->ami_is_amikey_2) {
                    kbc_at_log("ATkbc: set extended controller RAM\n");
                    dev->wantdata      = 1;
                    dev->state         = STATE_KBC_PARAM;
                    dev->command_phase = 1;
                    ret = 0;
                }
            }
            break;

        case 0xb0 ... 0xb3:
            /* set KBC lines P10-P13 (P1 bits 0-3) low */
            kbc_at_log("ATkbc: set KBC lines P10-P13 (P1 bits 0-3) low\n");
            if (!(dev->flags & DEVICE_PCI) || (val > 0xb1))
                dev->p1 &= ~(1 << (val & 0x03));
            kbc_delay_to_ob(dev, dev->ob, 0, 0x00);
            dev->pending++;
            ret = 0;
            break;

        /* TODO: The ICS SB486PV sends command B4 but expects to read *TWO* bytes. */
        case 0xb4: case 0xb5:
            /* set KBC lines P22-P23 (P2 bits 2-3) low */
            kbc_at_log("ATkbc: set KBC lines P22-P23 (P2 bits 2-3) low\n");
            if (!(dev->flags & DEVICE_PCI))
                write_p2(dev, dev->p2 & ~(4 << (val & 0x01)));
            if (machines[machine].init == machine_at_sb486pv_init)
                kbc_delay_to_ob(dev, 0x03, 0, 0x00);
            else
                kbc_delay_to_ob(dev, dev->ob, 0, 0x00);
            dev->pending++;
            ret = 0;
            break;

        case 0xb8 ... 0xbb:
            /* set KBC lines P10-P13 (P1 bits 0-3) high */
            kbc_at_log("ATkbc: set KBC lines P10-P13 (P1 bits 0-3) high\n");
            if (!(dev->flags & DEVICE_PCI) || (val > 0xb9)) {
                dev->p1 |= (1 << (val & 0x03));
                kbc_delay_to_ob(dev, dev->ob, 0, 0x00);
                dev->pending++;
            }
            ret = 0;
            break;

        case 0xbc: case 0xbd:
            /* set KBC lines P22-P23 (P2 bits 2-3) high */
            kbc_at_log("ATkbc: set KBC lines P22-P23 (P2 bits 2-3) high\n");
            if (!(dev->flags & DEVICE_PCI))
                write_p2(dev, dev->p2 | (4 << (val & 0x01)));
            kbc_delay_to_ob(dev, dev->ob, 0, 0x00);
            dev->pending++;
            ret = 0;
            break;

        case 0xc1: /* write P1 */
            kbc_at_log("ATkbc: AMI - write P1\n");
            dev->wantdata  = 1;
            dev->state     = STATE_KBC_PARAM;
            ret = 0;
            break;

        case 0xc4:
            if (dev->ami_is_megakey) {
                /* set KBC line P14 low */
                kbc_at_log("ATkbc: set KBC line P14 (P1 bit 4) low\n");
                dev->p1 &= 0xef;
                kbc_delay_to_ob(dev, dev->ob, 0, 0x00);
                dev->pending++;
                ret = 0;
            }
            break;
        case 0xc5:
            if (dev->ami_is_megakey) {
                /* set KBC line P15 low */
                kbc_at_log("ATkbc: set KBC line P15 (P1 bit 5) low\n");
                dev->p1 &= 0xdf;
                kbc_delay_to_ob(dev, dev->ob, 0, 0x00);
                dev->pending++;
                ret = 0;
            }
            break;

        case 0xc8:
            /*
             * unblock KBC lines P22/P23
             * (allow command D1 to change bits 2/3 of P2)
             */
            kbc_at_log("ATkbc: AMI - unblock KBC lines P22 and P23\n");
            dev->ami_flags &= 0xfb;
            ret = 0;
            break;

        case 0xc9:
            /*
             * block KBC lines P22/P23
             * (disallow command D1 from changing bits 2/3 of the port)
             */
            kbc_at_log("ATkbc: AMI - block KBC lines P22 and P23\n");
            dev->ami_flags |= 0x04;
            ret = 0;
            break;

        case 0xca: /* read keyboard mode */
            kbc_at_log("ATkbc: AMI - read keyboard mode\n");
            kbc_delay_to_ob(dev, dev->ami_flags, 0, 0x00);
            ret = 0;
            break;

        case 0xcb: /* set keyboard mode */
            kbc_at_log("ATkbc: AMI - set keyboard mode\n");
            dev->wantdata  = 1;
            dev->state     = STATE_KBC_PARAM;
            ret = 0;
            break;

        case 0xcc:
            if (dev->ami_is_megakey) {
                /* set KBC line P14 high */
                kbc_at_log("ATkbc: set KBC line P14 (P1 bit 4) high\n");
                dev->p1 |= 0x10;
                kbc_delay_to_ob(dev, dev->ob, 0, 0x00);
                dev->pending++;
                ret = 0;
            }
            break;
        case 0xcd:
            /* set KBC line P15 high */
            if (dev->ami_is_megakey) {
                kbc_at_log("ATkbc: set KBC line P15 (P1 bit 5) high\n");
                dev->p1 |= 0x20;
                kbc_delay_to_ob(dev, dev->ob, 0, 0x00);
                dev->pending++;
                ret = 0;
            }
            break;

        case 0xef: /* ??? - sent by AMI486 */
            kbc_at_log("ATkbc: ??? - sent by AMI486\n");
            ret = 0;
            break;
    }

    return ret;
}

static uint8_t
write_cmd_data_sis(void *priv, uint8_t val)
{
    atkbc_t *dev = (atkbc_t *) priv;

    switch (dev->command) {
        /* 0x40 - 0x5F are aliases for 0x60-0x7F */
        case 0x40 ... 0x5f:
            kbc_at_log("ATkbc: SIS - alias write to %02X\n", dev->command & 0x1f);
            dev->mem[(dev->command & 0x1f) + 0x20] = val;
            if (dev->command == 0x60)
                write_cmd(dev, val);
            return 0;

        case 0xcb: /* set keyboard mode */
            kbc_at_log("ATkbc: SIS - set keyboard mode\n");
            dev->ami_flags = val;
            dev->misc_flags &= ~FLAG_PS2;
            if (val & 0x01) {
                kbc_at_log("ATkbc: SIS: Emulate PS/2 keyboard\n");
                dev->misc_flags |= FLAG_PS2;
                kbc_at_do_poll = kbc_at_poll_ps2;
            } else {
                kbc_at_log("ATkbc: SIS: Emulate AT keyboard\n");
                kbc_at_do_poll = kbc_at_poll_at;
            }
            return 0;

        default:
            break;
    }

    return 1;
}

static uint8_t
write_cmd_sis(void *priv, uint8_t val)
{
    atkbc_t *dev     = (atkbc_t *) priv;
    uint8_t  ret     = 1;

    switch (val) {
        default:
            break;

        case 0x00 ... 0x1f:
            kbc_at_log("ATkbc: SIS - alias read from %08X\n", val);
            kbc_delay_to_ob(dev, dev->mem[val + 0x20], 0, 0x00);
            ret = 0;
            break;

        case 0x40 ... 0x5f:
            kbc_at_log("ATkbc: SIS - alias write to %08X\n", dev->command);
            dev->wantdata = 1;
            dev->state    = STATE_KBC_PARAM;
            ret = 0;
            break;

        case 0xa0: /* copyright message */
            kbc_at_queue_add(dev, 0x28);
            kbc_at_queue_add(dev, 0x00);
            ret = 0;
            break;

        case 0xa1: /* get controller version */
            kbc_at_log("ATkbc: SIS - get controller version\n");
            kbc_delay_to_ob(dev, 'H', 0, 0x00);
            ret = 0;
            break;

        case 0xa4: /* write clock = low */
            if (!(dev->misc_flags & FLAG_PS2)) {
                kbc_at_log("ATkbc: SIS - write clock = low\n");
                dev->misc_flags &= ~FLAG_CLOCK;
                ret = 0;
            }
            break;

        case 0xa5: /* write clock = high */
            if (!(dev->misc_flags & FLAG_PS2)) {
                kbc_at_log("ATkbc: SIS - write clock = high\n");
                dev->misc_flags |= FLAG_CLOCK;
                ret = 0;
            }
            break;

        case 0xa6: /* read clock */
            if (!(dev->misc_flags & FLAG_PS2)) {
                kbc_at_log("ATkbc: SIS - read clock\n");
                kbc_delay_to_ob(dev, (dev->misc_flags & FLAG_CLOCK) ? 0xff : 0x00, 0, 0x00);
                ret = 0;
            }
            break;

        case 0xa7: /* write cache bad */
            if (!(dev->misc_flags & FLAG_PS2)) {
                kbc_at_log("ATkbc: SIS - write cache bad\n");
                dev->misc_flags &= FLAG_CACHE;
                ret = 0;
            }
            break;

        case 0xa8: /* write cache good */
            if (!(dev->misc_flags & FLAG_PS2)) {
                kbc_at_log("ATkbc: SIS - write cache good\n");
                dev->misc_flags |= FLAG_CACHE;
                ret = 0;
            }
            break;

        case 0xa9: /* read cache */
            if (!(dev->misc_flags & FLAG_PS2)) {
                kbc_at_log("ATkbc: SIS - read cache\n");
                kbc_delay_to_ob(dev, (dev->misc_flags & FLAG_CACHE) ? 0xff : 0x00, 0, 0x00);
                ret = 0;
            }
            break;

        case 0xb0 ... 0xb1:
            /* set KBC lines P10-P11 (P1 bits 0-1) low */
            if (!(dev->misc_flags & FLAG_PS2)) {
                kbc_at_log("ATkbc: set KBC lines P10-P11 (P1 bits 0-3) low\n");
                dev->p1 &= ~(1 << (val & 0x03));
                kbc_delay_to_ob(dev, dev->ob, 0, 0x00);
                dev->pending++;
                ret = 0;
            }
            break;

        case 0xb8 ... 0xb9:
            /* set KBC lines P10-P11 (P1 bits 0-1) high */
            kbc_at_log("ATkbc: set KBC lines P10-P11 (P1 bits 0-3) high\n");
            if (!(dev->misc_flags & FLAG_PS2)) {
                dev->p1 |= (1 << (val & 0x03));
                kbc_delay_to_ob(dev, dev->ob, 0, 0x00);
                dev->pending++;
            }
            ret = 0;
            break;

        case 0xc1: /* set port P17 to 0 & KBLOCK disabled */
            kbc_at_log("ATkbc: SIS - set port P17 to 0 & KBLOCK disabled\n");
            if (!dev->kblock_switch)
                dev->p1 &= 0x7f;
            ret = 0;
            break;
        case 0xc7: /* set port P17 to 1 */
            kbc_at_log("ATkbc: SIS - set port P17 to 1\n");
            if (!dev->kblock_switch)
                dev->p1 |= 0x80;
            ret = 0;
            break;

        case 0xca: /* read keyboard mode */
            kbc_at_log("ATkbc: AMI - read keyboard mode\n");
            kbc_delay_to_ob(dev, dev->ami_flags, 0, 0x00);
            ret = 0;
            break;

        case 0xcb: /* set keyboard mode */
            kbc_at_log("ATkbc: AMI - set keyboard mode\n");
            dev->wantdata  = 1;
            dev->state     = STATE_KBC_PARAM;
            ret = 0;
            break;

        case 0xd6: /* enable KBLOCK switch */
            kbc_at_log("ATkbc: SIS - enable KBLOCK switch\n");
            dev->kblock_switch = 1;
            ret = 0;
            break;
        case 0xd7: /* disable KBLOCK switch */
            kbc_at_log("ATkbc: SIS - disable KBLOCK switch\n");
            dev->kblock_switch = 0;
            ret = 0;
            break;
    }

    return ret;
}

static uint8_t
write_cmd_umc(void *priv, uint8_t val)
{
    atkbc_t *dev     = (atkbc_t *) priv;
    uint8_t  ret     = 1;

    switch (val) {
        default:
            break;

        case 0xa0: /* copyright message */
            kbc_at_queue_add(dev, 0x28);
            kbc_at_queue_add(dev, 0x28);
            kbc_at_queue_add(dev, 0x28);
            kbc_at_queue_add(dev, 0x00);
            ret = 0;
            break;

        case 0xa1: /* get controller version */
            kbc_at_log("ATkbc: UMC - get controller version\n");
            kbc_delay_to_ob(dev, dev->ami_revision, 0, 0x00);
            ret = 0;
            break;
    }

    return ret;
}

static uint8_t
write_cmd_data_award(void *priv, uint8_t val)
{
    atkbc_t *dev = (atkbc_t *) priv;
    uint8_t  ret = 1;

    switch (val) {
        default:
            break;

        case 0xcb: /* set keyboard mode */
            kbc_at_log("ATkbc: AMI - set keyboard mode\n");
            dev->ami_flags = val;
            dev->misc_flags &= ~FLAG_PS2;
            if (val & 0x01) {
                kbc_at_log("ATkbc: AMI: Emulate PS/2 keyboard\n");
                dev->misc_flags |= FLAG_PS2;
                kbc_at_do_poll = kbc_at_poll_ps2;
            } else {
                kbc_at_log("ATkbc: AMI: Emulate AT keyboard\n");
                kbc_at_do_poll = kbc_at_poll_at;
            }
            ret = 0;
            break;
    }

    return ret;
}

static uint8_t
write_cmd_award(void *priv, uint8_t val)
{
    atkbc_t *dev = (atkbc_t *) priv;
    uint8_t  ret = 1;

    switch (val) {
        default:
            break;

        case 0x90 ... 0x9f: /* Write low nibble to (Port13-Port10) */
            kbc_at_log("ATkbc: Award - write low nibble to (Port13-Port10)\n");
            dev->p1 = (dev->p1 & 0xf0) | (val & 0x0f);
            ret = 0;
            break;

        case 0xa1: /* get controller version */
            kbc_at_log("ATkbc: AMI - get controller version\n");
            kbc_delay_to_ob(dev, dev->ami_revision, 0, 0x00);
            ret = 0;
            break;

        case 0xa4: /* check if password installed */
            kbc_at_log("ATkbc: check if password installed\n");
            kbc_delay_to_ob(dev, 0xf1, 0, 0x00);
            ret = 0;
            break;

        case 0xa5: /* do nothing */
            kbc_at_log("ATkbc: do nothing\n");
            ret = 0;
            break;

        /* TODO: Make this command do nothing on the Regional HT6542,
                 or else, Efflixi's Award OPTi 495 BIOS gets a stuck key
                 in Norton Commander 3.0. */
        case 0xaf: /* read keyboard version */
            kbc_at_log("ATkbc: read keyboard version\n");
            kbc_delay_to_ob(dev, dev->award_revision, 0, 0x00);
            ret = 0;
            break;

        case 0xb0 ... 0xb3:
            /* set KBC lines P10-P13 (P1 bits 0-3) low */
            kbc_at_log("ATkbc: set KBC lines P10-P13 (P1 bits 0-3) low\n");
            dev->p1 &= ~(1 << (val & 0x03));
            kbc_delay_to_ob(dev, dev->ob, 0, 0x00);
            ret = 0;
            break;

        /* TODO: The ICS SB486PV sends command B4 but expects to read *TWO* bytes. */
        case 0xb4: case 0xb5:
            /* set KBC lines P22-P23 (P2 bits 2-3) low */
            kbc_at_log("ATkbc: set KBC lines P22-P23 (P2 bits 2-3) low\n");
            write_p2(dev, dev->p2 & ~(4 << (val & 0x01)));
            kbc_delay_to_ob(dev, dev->ob, 0, 0x00);
            ret = 0;
            break;

        case 0xb6 ... 0xb7:
            /* set KBC lines P14-P15 (P1 bits 4-5) low */
            kbc_at_log("ATkbc: set KBC lines P14-P15 (P1 bits 4-5) low\n");
            dev->p1 &= ~(0x10 << (val & 0x01));
            kbc_delay_to_ob(dev, dev->ob, 0, 0x00);
            ret = 0;
            break;

        case 0xb8 ... 0xbb:
            /* set KBC lines P10-P13 (P1 bits 0-3) high */
            kbc_at_log("ATkbc: set KBC lines P10-P13 (P1 bits 0-3) high\n");
            dev->p1 |= (1 << (val & 0x03));
            kbc_delay_to_ob(dev, dev->ob, 0, 0x00);
            ret = 0;
            break;

        case 0xbc: case 0xbd:
            /* set KBC lines P22-P23 (P2 bits 2-3) high */
            kbc_at_log("ATkbc: set KBC lines P22-P23 (P2 bits 2-3) high\n");
            write_p2(dev, dev->p2 | (4 << (val & 0x01)));
            kbc_delay_to_ob(dev, dev->ob, 0, 0x00);
            ret = 0;
            break;

        case 0xbe ... 0xbf:
            /* set KBC lines P14-P15 (P1 bits 4-5) high */
            kbc_at_log("ATkbc: set KBC lines P14-P15 (P1 bits 4-5) high\n");
            dev->p1 |= (0x10 << (val & 0x01));
            kbc_delay_to_ob(dev, dev->ob, 0, 0x00);
            ret = 0;
            break;

        case 0xc8:
            /*
             * unblock KBC lines P22/P23
             * (allow command D1 to change bits 2/3 of P2)
             */
            kbc_at_log("ATkbc: AMI - unblock KBC lines P22 and P23\n");
            dev->ami_flags &= 0xfb;
            ret = 0;
            break;

        case 0xc9:
            /*
             * block KBC lines P22/P23
             * (disallow command D1 from changing bits 2/3 of the port)
             */
            kbc_at_log("ATkbc: AMI - block KBC lines P22 and P23\n");
            dev->ami_flags |= 0x04;
            ret = 0;
            break;

        case 0xca: /* read keyboard mode */
            kbc_at_log("ATkbc: AMI - read keyboard mode\n");
            kbc_delay_to_ob(dev, dev->ami_flags, 0, 0x00);
            ret = 0;
            break;

        case 0xcb: /* set keyboard mode */
            kbc_at_log("ATkbc: AMI - set keyboard mode\n");
            dev->wantdata  = 1;
            dev->state     = STATE_KBC_PARAM;
            ret = 0;
            break;

        case 0xe1 ... 0xef: /* Active output ports */
            kbc_at_log("ATkbc: Award - active output ports\n");
            write_p2(dev, (dev->p2 & 0xf1) | (val & 0x0e));
            ret = 0;
            break;
    }

    return ret;
}

static uint8_t
write_cmd_data_chips(void *priv, uint8_t val)
{
    atkbc_t *dev = (atkbc_t *) priv;
    uint8_t  ret = 1;

    switch (dev->command) {
        default:
            break;

        case 0xa1: /* CHIPS extensions */
            kbc_at_log("ATkbc: C&T - CHIPS extensions\n");
            if (dev->command_phase == 1) {
                switch (val) {
                    default:
                        break;
                    case 0x00: /* return ID  */
                        kbc_at_log("ATkbc: C&T - return ID\n");
                        kbc_delay_to_ob(dev, dev->chips_revision, 0, 0x00);
                        break;
                    case 0x02: /* write input port */
                        kbc_at_log("ATkbc: C&T - write input port\n");
                        dev->mem_addr      = val;
                        dev->wantdata      = 1;
                        dev->state         = STATE_KBC_PARAM;
                        dev->command_phase = 2;
                        break;
                    case 0x04: /* select turbo switch input */
                        kbc_at_log("ATkbc: C&T - select turbo switch input\n");
                        dev->mem_addr      = val;
                        dev->wantdata      = 1;
                        dev->state         = STATE_KBC_PARAM;
                        dev->command_phase = 2;
                        break;
                    case 0x05: /* select turbo LED output */
                        kbc_at_log("ATkbc: C&T - select turbo LED output\n");
                        dev->mem_addr      = val;
                        dev->wantdata      = 1;
                        dev->state         = STATE_KBC_PARAM;
                        dev->command_phase = 2;
                        break;
                }
            } else if (dev->command_phase == 2) {
                switch (dev->mem_addr) {
                    default:
                        break;
                    case 0x02: /* write input port  */
                        kbc_at_log("ATkbc: C&T - write iput port\n");
                        dev->p1 = val;
                        break;
                }
                dev->command_phase      = 0;
            }
            ret = 0;
            break;
    }

    return ret;
}

static uint8_t
write_cmd_chips(void *priv, uint8_t val)
{
    atkbc_t *dev = (atkbc_t *) priv;
    uint8_t  ret = 1;

    switch (val) {
        default:
            break;

        case 0xa1: /* CHIPS extensions */
            kbc_at_log("ATkbc: C&T - CHIPS extensions\n");
            dev->wantdata      = 1;
            dev->state         = STATE_KBC_PARAM;
            dev->command_phase = 1;
            ret = 0;
            break;

        case 0xb3: /* Unknown */
            kbc_at_log("ATkbc: C&T - Unknown\n");
            kbc_delay_to_ob(dev, dev->ob, 0, 0x00);
            dev->pending++;
            ret = 0;
            break;
    }

    return ret;
}

static uint8_t
write_cmd_data_phoenix(void *priv, uint8_t val)
{
    atkbc_t *dev = (atkbc_t *) priv;
    uint8_t  ret = 1;

    switch (dev->command) {
        default:
            break;

        /* TODO: Make this actually load the password. */
        case 0xa3: /* Load Extended Password */
            kbc_at_log("ATkbc: Phoenix - Load Extended Password\n");
            if (val == 0x00)
                dev->command_phase = 0;
            else {
                dev->wantdata      = 1;
                dev->state         = STATE_KBC_PARAM;
            }
            ret = 0;
            break;

        case 0xaf: /* Set Inactivity Timer */
            kbc_at_log("ATkbc: Phoenix - Set Inactivity Timer\n");
            dev->mem[0x3a]    = val;
            dev->command_phase = 0;
            ret = 0;
            break;

        case 0xb8: /* Set Extended Memory Access Index */
            kbc_at_log("ATkbc: Phoenix - Set Extended Memory Access Index\n");
            dev->mem_addr      = val;
            dev->command_phase = 0;
            ret = 0;
            break;

        case 0xbb: /* Set Extended Memory */
            kbc_at_log("ATkbc: Phoenix - Set Extended Memory\n");
            dev->mem[dev->mem_addr] = val;
            dev->command_phase      = 0;
            ret = 0;
            break;

        case 0xbd: /* Set MultiKey Variable */
            kbc_at_log("ATkbc: Phoenix - Set MultiKey Variable\n");
            if ((dev->mem_addr > 0) && (dev->mem_addr <= multikey_vars[0x00]))
                dev->mem[multikey_vars[dev->mem_addr]] = val;
            dev->command_phase      = 0;
            ret = 0;
            break;

        case 0xc7: /* Set Port1 bits */
            kbc_at_log("ATkbc: Phoenix - Set Port1 bits\n");
            dev->p1           |= val;
            dev->command_phase = 0;
            ret = 0;
            break;

        case 0xc8: /* Clear Port1 bits */
            kbc_at_log("ATkbc: Phoenix - Clear Port1 bits\n");
            dev->p1           &= ~val;
            dev->command_phase = 0;
            ret = 0;
            break;

        case 0xc9: /* Set Port2 bits */
            kbc_at_log("ATkbc: Phoenix - Set Port2 bits\n");
            write_p2(dev, dev->p2 | val);
            dev->command_phase = 0;
            ret = 0;
            break;

        case 0xca: /* Clear Port2 bits */
            kbc_at_log("ATkbc: Phoenix - Clear Port2 bits\n");
            write_p2(dev, dev->p2 & ~val);
            dev->command_phase = 0;
            ret = 0;
            break;
    }

    return ret;
}

static uint8_t
write_cmd_phoenix(void *priv, uint8_t val)
{
    atkbc_t *dev     = (atkbc_t *) priv;
    uint8_t  ret     = 1;

    switch (val) {
        default:
            break;

        case 0x00 ... 0x1f:
            kbc_at_log("ATkbc: Phoenix - alias read from %08X\n", val);
            kbc_delay_to_ob(dev, dev->mem[val + 0x20], 0, 0x00);
            ret = 0;
            break;

        case 0x40 ... 0x5f:
            kbc_at_log("ATkbc: Phoenix - alias write to %08X\n", dev->command);
            dev->wantdata = 1;
            dev->state    = STATE_KBC_PARAM;
            ret = 0;
            break;

        case 0xa2: /* Test Extended Password */
            kbc_at_log("ATkbc: Phoenix - Test Extended Password\n");
            kbc_at_queue_add(dev, 0xf1); /* Extended Password not loaded */
            ret = 0;
            break;

        /* TODO: Make this actually load the password. */
        case 0xa3: /* Load Extended Password */
            kbc_at_log("ATkbc: Phoenix - Load Extended Password\n");
            dev->wantdata = 1;
            dev->state    = STATE_KBC_PARAM;
            ret = 0;
            break;

        case 0xaf: /* Set Inactivity Timer */
            kbc_at_log("ATkbc: Phoenix - Set Inactivity Timer\n");
            dev->wantdata = 1;
            dev->state    = STATE_KBC_PARAM;
            ret = 0;
            break;

        case 0xb8: /* Set Extended Memory Access Index */
            kbc_at_log("ATkbc: Phoenix - Set Extended Memory Access Index\n");
            dev->wantdata = 1;
            dev->state    = STATE_KBC_PARAM;
            ret = 0;
            break;

        case 0xb9: /* Get Extended Memory Access Index */
            kbc_at_log("ATkbc: Phoenix - Get Extended Memory Access Index\n");
            kbc_at_queue_add(dev, dev->mem_addr);
            ret = 0;
            break;

        case 0xba: /* Get Extended Memory */
            kbc_at_log("ATkbc: Phoenix - Get Extended Memory\n");
            kbc_at_queue_add(dev, dev->mem[dev->mem_addr]);
            ret = 0;
            break;

        case 0xbb: /* Set Extended Memory */
            kbc_at_log("ATkbc: Phoenix - Set Extended Memory\n");
            dev->wantdata = 1;
            dev->state    = STATE_KBC_PARAM;
            ret = 0;
            break;

        case 0xbc: /* Get MultiKey Variable */
            kbc_at_log("ATkbc: Phoenix - Get MultiKey Variable\n");
            if (dev->mem_addr == 0)
                kbc_at_queue_add(dev, multikey_vars[dev->mem_addr]);
            else if (dev->mem_addr <= multikey_vars[dev->mem_addr])
                kbc_at_queue_add(dev, dev->mem[multikey_vars[dev->mem_addr]]);
            else
                kbc_at_queue_add(dev, 0xff);
            ret = 0;
            break;

        case 0xbd: /* Set MultiKey Variable */
            kbc_at_log("ATkbc: Phoenix - Set MultiKey Variable\n");
            dev->wantdata = 1;
            dev->state    = STATE_KBC_PARAM;
            ret = 0;
            break;

        case 0xc7: /* Set Port1 bits */
            kbc_at_log("ATkbc: Phoenix - Set Port1 bits\n");
            dev->wantdata  = 1;
            dev->state     = STATE_KBC_PARAM;
            ret = 0;
            break;

        case 0xc8: /* Clear Port1 bits */
            kbc_at_log("ATkbc: Phoenix - Clear Port1 bits\n");
            dev->wantdata  = 1;
            dev->state     = STATE_KBC_PARAM;
            ret = 0;
            break;

        case 0xc9: /* Set Port2 bits */
            kbc_at_log("ATkbc: Phoenix - Set Port2 bits\n");
            dev->wantdata  = 1;
            dev->state     = STATE_KBC_PARAM;
            ret = 0;
            break;

        case 0xca: /* Clear Port2 bits */
            kbc_at_log("ATkbc: Phoenix - Clear Port2 bits\n");
            dev->wantdata  = 1;
            dev->state     = STATE_KBC_PARAM;
            ret = 0;
            break;

        /* TODO: Handle these three commands properly - configurable
                 revision level and proper CPU bits. */
        case 0xd5: /* Read MultiKey code revision level */
            kbc_at_log("ATkbc: Phoenix - Read MultiKey code revision level\n");
            kbc_at_queue_add(dev, dev->phoenix_revision >> 8);
            kbc_at_queue_add(dev, dev->phoenix_revision & 0xff);
            ret = 0;
            break;

        case 0xd6: /* Read Version Information */
            kbc_at_log("ATkbc: Phoenix - Read Version Information\n");
            kbc_at_queue_add(dev, 0x81);
            if (dev->misc_flags & FLAG_PS2)
                kbc_at_queue_add(dev, 0xac);
            else
                kbc_at_queue_add(dev, 0xaa);
            ret = 0;
            break;

        case 0xd7: /* Read MultiKey model numbers */
            kbc_at_log("ATkbc: Phoenix - Read MultiKey model numbers\n");
            if (dev->misc_flags & FLAG_PS2) {
                if (dev->flags & DEVICE_PCI) {
                    kbc_at_queue_add(dev, 0x02);
                    kbc_at_queue_add(dev, 0x87);
                    kbc_at_queue_add(dev, 0x02);
                } else {
                    kbc_at_queue_add(dev, 0x99);
                    kbc_at_queue_add(dev, 0x75);
                    kbc_at_queue_add(dev, 0x01);
                }
            } else {
                kbc_at_queue_add(dev, 0x90);
                kbc_at_queue_add(dev, 0x88);
                kbc_at_queue_add(dev, 0xd0);
            }
            ret = 0;
            break;

        /* NOTE: The MultiKey/42i reference does not document these at all.
                 The ADI 386SX BIOS uses these commands but it also uses
                 commands B8 and BB with a parameters, which clearly indicates a
                 Phoenix KBC. So either these are undocumented or were present
                 in an early Phoenix MultiKey variant but later removed - the
                 MultiKey/42i reference does say a number of features were
                 removed, so these may have been among them, and we have no
                 earlier MultiKey reference to look at. */
        case 0xe1 ... 0xef: /* Active output ports */
            kbc_at_log("ATkbc: Phoenix - active output ports\n");
            write_p2(dev, (dev->p2 & 0xf1) | (val & 0x0e));
            ret = 0;
            break;
    }

    return ret;
}

static uint8_t
write_cmd_olivetti(void *priv, uint8_t val)
{
    atkbc_t *dev = (atkbc_t *) priv;
    uint8_t  ret = 1;

    switch (val) {
        default:
            break;

        case 0x80: /* Olivetti-specific command */
            /*
             * bit 7: bus expansion board present (M300) / keyboard unlocked (M290)
             * bits 4-6: ???
             * bit 3: fast ram check (if inactive keyboard works erratically)
             * bit 2: keyboard fuse present
             * bits 0-1: ???
             */
            kbc_delay_to_ob(dev, (0x0c | (is386 ? 0x00 : 0x80)) & 0xdf, 0, 0x00);
            dev->p1 = ((dev->p1 + 1) & 3) | (dev->p1 & 0xfc);
            ret = 0;
            break;
    }

    return ret;
}

static uint8_t
write_cmd_data_quadtel(void *priv, UNUSED(uint8_t val))
{
    const atkbc_t *dev = (atkbc_t *) priv;
    uint8_t        ret = 1;

    switch (dev->command) {
        default:
            break;

        case 0xcf: /*??? - sent by MegaPC BIOS*/
            kbc_at_log("ATkbc: ??? - sent by MegaPC BIOS\n");
            ret = 0;
            break;
    }

    return ret;
}

static uint8_t
write_cmd_quadtel(void *priv, uint8_t val)
{
    atkbc_t *dev = (atkbc_t *) priv;
    uint8_t  ret = 1;

    switch (val) {
        default:
            break;

        case 0xaf:
            kbc_at_log("ATkbc: bad KBC command AF\n");
            break;

        case 0xcf: /*??? - sent by MegaPC BIOS*/
            kbc_at_log("ATkbc: ??? - sent by MegaPC BIOS\n");
            dev->wantdata  = 1;
            dev->state     = STATE_KBC_PARAM;
            ret = 0;
            break;
    }

    return ret;
}

static uint8_t
write_cmd_data_toshiba(void *priv, uint8_t val)
{
    const atkbc_t *dev = (atkbc_t *) priv;
    uint8_t        ret = 1;

    switch (dev->command) {
        default:
            break;

        case 0xb6: /* T3100e - set color/mono switch */
            kbc_at_log("ATkbc: T3100e - set color/mono switch\n");
            t3100e_mono_set(val);
            ret = 0;
            break;
    }

    return ret;
}

static uint8_t
write_cmd_toshiba(void *priv, uint8_t val)
{
    atkbc_t *dev = (atkbc_t *) priv;
    uint8_t  ret = 1;

    switch (val) {
        default:
            break;

        case 0xaf:
            kbc_at_log("ATkbc: bad KBC command AF\n");
            break;

        case 0xb0: /* T3100e: Turbo on */
            kbc_at_log("ATkbc: T3100e: Turbo on\n");
            t3100e_turbo_set(1);
            ret = 0;
            break;

        case 0xb1: /* T3100e: Turbo off */
            kbc_at_log("ATkbc: T3100e: Turbo off\n");
            t3100e_turbo_set(0);
            ret = 0;
            break;

        case 0xb2: /* T3100e: Select external display */
            kbc_at_log("ATkbc: T3100e: Select external display\n");
            t3100e_display_set(0x00);
            ret = 0;
            break;

        case 0xb3: /* T3100e: Select internal display */
            kbc_at_log("ATkbc: T3100e: Select internal display\n");
            t3100e_display_set(0x01);
            ret = 0;
            break;

        case 0xb4: /* T3100e: Get configuration / status */
            kbc_at_log("ATkbc: T3100e: Get configuration / status\n");
            kbc_delay_to_ob(dev, t3100e_config_get(), 0, 0x00);
            ret = 0;
            break;

        case 0xb5: /* T3100e: Get colour / mono byte */
            kbc_at_log("ATkbc: T3100e: Get colour / mono byte\n");
            kbc_delay_to_ob(dev, t3100e_mono_get(), 0, 0x00);
            ret = 0;
            break;

        case 0xb6: /* T3100e: Set colour / mono byte */
            kbc_at_log("ATkbc: T3100e: Set colour / mono byte\n");
            dev->wantdata  = 1;
            dev->state     = STATE_KBC_PARAM;
            ret = 0;
            break;

        /* TODO: Toshiba KBC mode switching. */
        case 0xb7: /* T3100e: Emulate PS/2 keyboard */
        case 0xb8: /* T3100e: Emulate AT keyboard */
            dev->misc_flags &= ~FLAG_PS2;
            if (val == 0xb7) {
                kbc_at_log("ATkbc: T3100e: Emulate PS/2 keyboard\n");
                dev->misc_flags |= FLAG_PS2;
                kbc_at_do_poll = kbc_at_poll_ps2;
            } else {
                kbc_at_log("ATkbc: T3100e: Emulate AT keyboard\n");
                kbc_at_do_poll = kbc_at_poll_at;
            }
            ret = 0;
            break;

        case 0xbb: /* T3100e: Read 'Fn' key.
                      Return it for right Ctrl and right Alt; on the real
                      T3100e, these keystrokes could only be generated
                      using 'Fn'. */
            kbc_at_log("ATkbc: T3100e: Read 'Fn' key\n");
            if (keyboard_recv(0xb8) || /* Right Alt */
                keyboard_recv(0x9d))   /* Right Ctrl */
                kbc_delay_to_ob(dev, 0x04, 0, 0x00);
            else
                kbc_delay_to_ob(dev, 0x00, 0, 0x00);
            ret = 0;
            break;

        case 0xbc: /* T3100e: Reset Fn+Key notification */
            kbc_at_log("ATkbc: T3100e: Reset Fn+Key notification\n");
            t3100e_notify_set(0x00);
            ret = 0;
            break;
    }

    return ret;
}

static uint8_t
read_p1(atkbc_t *dev)
{
    /*
                                                                            P1 bits: 76543210
                                                                            -----------------
       IBM PS/1:                                                                     xxxxxxxx
       IBM PS/2 MCA:                                                                 xxxxx1xx
       IBM PS/2 Model 30-286:                                                        x0xxx1xx
       Intel AMI Pentium BIOS'es with AMI MegaKey KB-5 keyboard controller:          x1x1xxxx
       Acer:                                                                         xxxxx0xx
       Packard Bell PB450:                                                           xxxxx1xx
       P6RP4:                                                                        xx1xx1xx
       Epson Action Tower 2600:                                                      xxxx01xx
       TriGem Hawk:                                                                  xxxx11xx

       Machine input based on current code:                                          11111111
       Everything non-Green:    Pull down bit 7 if not PS/2 and keyboard is inhibited.
                                Pull down bit 6 if primary display is CGA.
       Xi8088:                  Pull down bit 6 if primary display is MDA.
       Acer:                    Pull down bit 6 if primary display is MDA.
                                Pull down bit 2 always (must be so to enable CMOS Setup).
       IBM PS/1:                Pull down bit 6 if current floppy drive is 3.5".
       IBM PS/2 Model 30-286:   Pull down bit 6 always (for 1.44M floppy).
                                Pull down bits 5 and 4 based on planar memory size.
       Epson Action Tower 2600: Pull down bit 3 always (for Epson logo).
       NCR:                     Pull down bit 5 always (power-on default speed = high).
                                Pull down bit 3 if there is no FPU.
                                Pull down bits 1 and 0 always?
       Compaq:                  Pull down bit 6 if Compaq dual-scan display is in use.
                                Pull down bit 5 if system board DIP switch is ON.
                                Pull down bit 4 if CPU speed selected is auto.
                                Pull down bit 3 if CPU speed selected is slow (4 MHz).
                                Pull down bit 2 if FPU is present.
                                Pull down bits 1 and 0 always?

       Bit 7: AT KBC only - keyboard inhibited (often physical lock): 0 = yes, 1 = no (also Compaq);
       Bit 6: Mostly, display: 0 = CGA, 1 = MDA, inverted on Xi8088 and Acer KBC's;
              Intel AMI MegaKey KB-5: Used for green features, SMM handler expects it to be set;
              IBM PS/1 Model 2011: 0 = current FDD is 3.5", 1 = current FDD is 5.25";
              IBM PS/2 Model 30-286: 0 = drive A is 1.44M, 1 = drive A is 720k;
              Compaq: 0 = Compaq dual-scan display, 1 = non-Compaq display.
       Bit 5: Mostly, manufacturing jumper: 0 = installed (infinite loop at POST), 1 = not installed;
              NCR: power-on default speed: 0 = high, 1 = low;
              IBM PS/2 Model 30-286: memory presence detect pin 1;
              Compaq: System board DIP switch 5: 0 = ON, 1 = OFF.
       Bit 4: (Which board?): RAM on motherboard: 0 = 512 kB, 1 = 256 kB;
              NCR: RAM on motherboard: 0 = unsupported, 1 = 512 kB;
              Intel AMI MegaKey KB-5: Must be 1;
              IBM PS/1: Ignored;
              IBM PS/2 Model 30-286: memory presence detect pin 2;
              Bit 5, 4:
                  1, 1: 256Kx2 SIMM memory installed;
                  1, 0: 256Kx4 SIMM memory installed;
                  0, 1: 1Mx2 SIMM memory installed;
                  0, 0: 1Mx4 SIMM memory installed.  
              Compaq: 0 = Auto speed selected, 1 = High speed selected.
       Bit 3: TriGem AMIKey: most significant bit of 2-bit OEM ID;
              NCR: Coprocessor detect (1 = yes, 0 = no);
              Compaq: 0 = Slow (4 MHz), 1 = Fast (8 MHz);
              Sometimes configured for clock switching;
       Bit 2: TriGem AMIKey: least significant bit of 2-bit OEM ID;
              Bit 3, 2:
                  1, 1: TriGem logo;
                  1, 0: Garbled logo;
                  0, 1: Epson logo;
                  0, 0: Generic AMI logo.
              NCR: Unused;
              IBM PS/2: Keyboard power: 0 = no power (fuse error), 1 = OK
              (for some reason, www.win.tue.nl has this in reverse);
              Compaq: FPU: 0 = 80287, 1 = none;
              Sometimes configured for clock switching;
       Bit 1: PS/2: Auxiliary device data in;
              Compaq: Reserved;
              NCR: High/auto speed.
       Bit 0: PS/2: Keyboard device data in;
              Compaq: Reserved;
              NCR: DMA mode.
     */
    uint8_t kbc_ven = dev->flags & KBC_VEN_MASK;
    uint8_t ret     = 0x00;

    if ((dev != NULL) && (kbc_ven == KBC_VEN_TOSHIBA))
        ret             = machine_get_p1(0xff);
    else
        ret             = machine_get_p1(dev->p1 & 0xfc) | (dev->p1 & 0x03);

    dev->p1 = ((dev->p1 + 1) & 0x03) | (dev->p1 & 0xfc);

    return ret;
}

static void
kbc_at_process_cmd(void *priv)
{
    atkbc_t *dev = (atkbc_t *) priv;
    int      bad = 1;
    uint8_t  mask;
    uint8_t kbc_ven = dev->flags & KBC_VEN_MASK;
    uint8_t  cmd_ac_conv[16] = { 0x0b, 2, 3, 4, 5, 6, 7, 8, 9, 0x0a, 0x1e, 0x30, 0x2e, 0x20, 0x12, 0x21 };

    if (dev->status & STAT_CD) {
        /* Controller command. */
        uint8_t cur_state = dev->state;

        dev->wantdata     = 0;
        dev->state        = STATE_MAIN_IBF;

        /* Clear the keyboard controller queue. */
        kbc_at_queue_reset(dev);

        /*
           If we have a vendor-specific handler, run that. Otherwise, or if
           that handler fails, attempt to process it as a generic command.
         */
        if (dev->write_cmd_ven)
            bad = dev->write_cmd_ven(dev, dev->ib);

        if (bad)  switch (dev->ib) {
            default:
                kbc_at_log(bad ? "ATkbc: bad controller command %02X\n" : "", dev->ib);
                break;

            /* Read data from KBC memory. */
            case 0x20 ... 0x3f:
                kbc_delay_to_ob(dev, dev->mem[dev->ib], 0, 0x00);
                if (dev->ib == 0x20)
                    dev->pending++;
                break;

            /* Write data to KBC memory. */
            case 0x60 ... 0x7f:
                dev->wantdata  = 1;
                dev->state     = STATE_KBC_PARAM;
                break;

            /* TODO: Are these undocmented VL82C113 commands? */
            case 0x80: /* Tulip command */
                kbc_at_log("ATkbc: Tulip command\n");
                kbc_delay_to_ob(dev, 0xff, 0, 0x00);
                break;

            case 0x8c: /* Tulip reset command */
                kbc_at_log("ATkbc: Tulip reset command\n");
                dev->wantdata = 1;
                dev->state = STATE_KBC_PARAM;
                break;

            case 0xa4: /* check if password installed */
                if (dev->misc_flags & FLAG_PS2) {
                    kbc_at_log("ATkbc: check if password installed\n");
                    kbc_delay_to_ob(dev, 0xf1, 0, 0x00);
                }
                break;

            case 0xa5: /* load security */
                kbc_at_log("ATkbc: load security\n");
                dev->wantdata = 1;
                dev->state = STATE_KBC_PARAM;
                break;

            case 0xa7: /* disable auxiliary port */
                if (dev->misc_flags & FLAG_PS2) {
                    kbc_at_log("ATkbc: disable auxiliary port\n");
                    set_enable_aux(dev, 0);
                }
                break;

            case 0xa8: /* Enable auxiliary port */
                if (dev->misc_flags & FLAG_PS2) {
                    kbc_at_log("ATkbc: enable auxiliary port\n");
                    set_enable_aux(dev, 1);
                }
                break;

            case 0xa9: /* Test auxiliary port */
                kbc_at_log("ATkbc: test auxiliary port\n");
                if (dev->misc_flags & FLAG_PS2)
                    kbc_delay_to_ob(dev, 0x00, 0, 0x00); /* no error, this is testing the channel 2 interface */
                break;

            case 0xaa: /* self-test */
                kbc_at_log("ATkbc: self-test\n");

                if (machine_has_flags_ex(MACHINE_PS2_KBC)) {
                    if (cur_state != STATE_RESET) {
                        kbc_at_log("ATkbc: self-test reinitialization\n");
                        dev->p1 |= 0xff;
                        write_p2(dev, 0x4b);
                        if (dev->irq[1] != 0xffff)
                            picintc(1 << dev->irq[1]);
                        if (dev->irq[0] != 0xffff)
                            picintc(1 << dev->irq[0]);
                    }

                    dev->status = (dev->status & 0x0f) | 0x60;

                    dev->mem[0x20] = 0x30;
                    dev->mem[0x22] = 0x0b;
                    dev->mem[0x25] = 0x02;
                    dev->mem[0x27] = 0xf8;
                    dev->mem[0x28] = 0xce;
                    dev->mem[0x29] = 0x0b;
                    dev->mem[0x30] = 0x0b;
                } else {
                    if (cur_state != STATE_RESET) {
                        kbc_at_log("ATkbc: self-test reinitialization\n");
                        dev->p1 |= 0xff;
                        write_p2(dev, 0xcf);
                        if (dev->irq[0] != 0xffff)
                            picintclevel(1 << dev->irq[0], &dev->irq_state);
                        dev->irq_state = 0;
                    }

                    dev->status = (dev->status & 0x0f) | 0x60;

                    dev->mem[0x20] = 0x10;
                    dev->mem[0x22] = 0x06;
                    dev->mem[0x25] = 0x01;
                    dev->mem[0x27] = 0xfb;
                    dev->mem[0x28] = 0xe0;
                    dev->mem[0x29] = 0x06;
                }

                dev->mem[0x21] = 0x01;
                dev->mem[0x2a] = 0x10;
                dev->mem[0x2b] = 0x20;
                dev->mem[0x2c] = 0x15;

                if (dev->ports[0] != NULL)
                    dev->ports[0]->out_new = -1;
                if (dev->ports[1] != NULL)
                    dev->ports[1]->out_new = -1;
                kbc_at_queue_reset(dev);

                kbc_at_queue_add(dev, 0x55);
                break;

            case 0xab: /* interface test */
                kbc_at_log("ATkbc: interface test\n");
                kbc_delay_to_ob(dev, 0x00, 0, 0x00); /*no error*/
                break;

            case 0xac: /* diagnostic dump */
                if (!(dev->misc_flags & FLAG_PS2)) {
                    kbc_at_log("ATkbc: diagnostic dump\n");
                    dev->mem[0x30] = (dev->p1 & 0xf0) | 0x80;
                    dev->mem[0x31] = dev->p2;
                    dev->mem[0x32] = 0x00;    /* T0 and T1. */
                    /* PSW - Program Status Word - always return 0x00 because we do not emulate this byte. */
                    dev->mem[0x33] = 0x00;
                    /* 20 bytes in high nibble in set 1, low nibble in set 1, set 1 space format = 60 bytes. */
                    for (uint8_t i = 0; i < 20; i++) {
                        kbc_at_queue_add(dev, cmd_ac_conv[dev->mem[i + 0x20] >> 4]);
                        kbc_at_queue_add(dev, cmd_ac_conv[dev->mem[i + 0x20] & 0x0f]);
                        kbc_at_queue_add(dev, 0x39);
                    }
                }
                break;

            case 0xad: /* disable keyboard */
                kbc_at_log("ATkbc: disable keyboard\n");
                set_enable_kbd(dev, 0);
                break;

            case 0xae: /* enable keyboard */
                kbc_at_log("ATkbc: enable keyboard\n");
                set_enable_kbd(dev, 1);
                break;

            case 0xc0: /* read P1 */
                kbc_at_log("ATkbc: read P1\n");
                kbc_delay_to_ob(dev, read_p1(dev), 0, 0x00);
                break;

            case 0xc1: /*Copy bits 0 to 3 of P1 to status bits 4 to 7*/
                if (dev->misc_flags & FLAG_PS2) {
                    kbc_at_log("ATkbc: copy bits 0 to 3 of P1 to status bits 4 to 7\n");
                    dev->status &= 0x0f;
                    dev->status |= (dev->p1 << 4);
                }
                break;

            case 0xc2: /*Copy bits 4 to 7 of P1 to status bits 4 to 7*/
                if (dev->misc_flags & FLAG_PS2) {
                    kbc_at_log("ATkbc: copy bits 4 to 7 of P1 to status bits 4 to 7\n");
                    dev->status &= 0x0f;
                    dev->status |= (dev->p1 & 0xf0);
                }
                break;

            case 0xd0: /* read P2 */
                kbc_at_log("ATkbc: read P2\n");
                mask = 0xff;
                if ((kbc_ven != KBC_VEN_OLIVETTI) && !(dev->misc_flags & FLAG_PS2) && (dev->mem[0x20] & 0x10))
                    mask &= 0xbf;
                kbc_delay_to_ob(dev, ((dev->p2 & 0xfd) | mem_a20_key) & mask, 0, 0x00);
                break;

            case 0xd1: /* write P2 */
                kbc_at_log("ATkbc: write P2\n");
                dev->wantdata  = 1;
                dev->state     = STATE_KBC_PARAM;
                break;

            case 0xd2: /* write keyboard output buffer */
                kbc_at_log("ATkbc: write keyboard output buffer\n");
                dev->wantdata  = 1;
                dev->state     = STATE_KBC_PARAM;
                break;

            case 0xd3: /* write auxiliary output buffer */
                if (dev->misc_flags & FLAG_PS2) {
                    kbc_at_log("ATkbc: write auxiliary output buffer\n");
                    dev->wantdata = 1;
                    dev->state = STATE_KBC_PARAM;
                }
                break;

            case 0xd4: /* write to auxiliary port */
                if (dev->misc_flags & FLAG_PS2) {
                    kbc_at_log("ATkbc: write to auxiliary port\n");
                    dev->wantdata = 1;
                    dev->state = STATE_KBC_PARAM;
                }
                break;

            case 0xdd: /* disable A20 address line */
            case 0xdf: /* enable A20 address line */
                kbc_at_log("ATkbc: %sable A20\n", (dev->ib == 0xdd) ? "dis" : "en");
                write_p2_fast_a20(dev, (dev->p2 & 0xfd) | (dev->ib & 0x02));
                break;

            case 0xe0: /* read test inputs */
                kbc_at_log("ATkbc: read test inputs\n");
                kbc_delay_to_ob(dev, 0x00, 0, 0x00);
                break;

            case 0xf0 ... 0xff: /* pulse P2 */
                kbc_at_log("ATkbc: pulse %01X\n", dev->ib & 0x0f);
                pulse_output(dev, dev->ib & 0x0f);
                break;
        }

        /* If the command needs data, remember the command. */
        if (dev->wantdata)
            dev->command = dev->ib;
    } else if (dev->wantdata) {
        /* Write data to controller. */
        dev->wantdata = 0;
        dev->state    = STATE_MAIN_IBF;

        /*
           Run the vendor-specific handler if we have one. Otherwise, or if it
           returns an error, log a bad controller command.
         */
        if (dev->write_cmd_data_ven)
            bad = dev->write_cmd_data_ven(dev, dev->ib);

        if (bad)  switch (dev->command) {
            default:
                kbc_at_log("ATkbc: bad controller command %02x data %02x\n", dev->command, dev->ib);
                break;

            case 0x60 ... 0x7f:
                dev->mem[(dev->command & 0x1f) + 0x20] = dev->ib;
                if (dev->command == 0x60)
                    write_cmd(dev, dev->ib);
                break;

            case 0x8c: /* Tulip reset command */
                kbc_at_log("ATkbc: Tulip rset command\n");

                dma_reset();
                dma_set_at(1);

                device_reset_all(DEVICE_ALL);

                cpu_alt_reset = 0;

                pci_reset();

                mem_a20_alt = 0;
                mem_a20_recalc();

                flushmmucache();

                resetx86();
                break;

            case 0xa5: /* load security */
                if (dev->misc_flags & FLAG_PS2) {
                    kbc_at_log("ATkbc: load security (%02X)\n", dev->ib);

                    if (dev->ib != 0x00) {
                        dev->wantdata = 1;
                        dev->state = STATE_KBC_PARAM;
                    }
                }
                break;

            case 0xd1: /* write P2 */
                kbc_at_log("ATkbc: write P2\n");
                /* Bit 2 of AMI flags is P22-P23 blocked (1 = yes, 0 = no),
                   discovered by reverse-engineering the AOpen Vi15G BIOS. */
                if (dev->ami_flags & 0x04) {
                    /* If keyboard controller lines P22-P23 are blocked,
                       we force them to remain unchanged. */
                    dev->ib &= ~0x0c;
                    dev->ib |= (dev->p2 & 0x0c);
                }
                write_p2(dev, dev->ib | 0x01);
                break;

            case 0xd2: /* write to keyboard output buffer */
                kbc_at_log("ATkbc: write to keyboard output buffer\n");
                kbc_delay_to_ob(dev, dev->ib, 0, 0x00);
                break;

            case 0xd3: /* write to auxiliary output buffer */
                kbc_at_log("ATkbc: write to auxiliary output buffer\n");
                kbc_delay_to_ob(dev, dev->ib, 2, 0x00);
                break;

            case 0xd4: /* write to auxiliary port */
                kbc_at_log("ATkbc: write to auxiliary port (%02X)\n", dev->ib);

                if (dev->ib == 0xbb)
                    break;

                if (machines[machine].init == machine_at_pb410a_init)
                    cpu_override_dynarec = 1;

                if (dev->misc_flags & FLAG_PS2) {
                    set_enable_aux(dev, 1);
                    if ((dev->ports[1] != NULL) && (dev->ports[1]->priv != NULL)) {
                        dev->ports[1]->wantcmd = 1;
                        dev->ports[1]->dat = dev->ib;
                        dev->state         = STATE_SEND_AUX;
                    } else
                        kbc_delay_to_ob(dev, 0xfe, 2, 0x40);
                }
                break;
        }
    }
}

static void
kbc_at_port_1_write(uint16_t port, uint8_t val, void *priv)
{
    atkbc_t *dev = (atkbc_t *) priv;
    uint8_t kbc_ven = dev->flags & KBC_VEN_MASK;
    uint8_t fast_a20 = (kbc_ven != KBC_VEN_SIEMENS);

    kbc_at_log("ATkbc: [%04X:%08X] write(%04X) = %02X\n", CS, cpu_state.pc, port, val);

    dev->status &= ~STAT_CD;

    if (fast_a20 && dev->wantdata && (dev->command == 0xd1)) {
        kbc_at_log("ATkbc: write P2\n");

        /* Fast A20 - ignore all other bits. */
        write_p2_fast_a20(dev, (dev->p2 & 0xfd) | (val & 0x02));

        dev->wantdata  = 0;
        dev->state     = STATE_MAIN_IBF;

        /*
           Explicitly clear IBF so that any preceding
           command is not executed.
         */
        dev->status   &= ~STAT_IFULL;
        return;
    }

    dev->ib = val;
    dev->status |= STAT_IFULL;
}

static void
kbc_at_port_2_write(uint16_t port, uint8_t val, void *priv)
{
    atkbc_t *dev = (atkbc_t *) priv;
    uint8_t kbc_ven = dev->flags & KBC_VEN_MASK;
    uint8_t fast_a20 = (kbc_ven != KBC_VEN_SIEMENS);

    kbc_at_log("ATkbc: [%04X:%08X] write(%04X) = %02X\n", CS, cpu_state.pc, port, val);

    dev->status |= STAT_CD;

    if (fast_a20 && (val == 0xd1)) {
        kbc_at_log("ATkbc: write P2\n");
        dev->wantdata  = 1;
        dev->state     = STATE_KBC_PARAM;
        dev->command = 0xd1;

        /*
           Explicitly clear IBF so that any preceding
           command is not executed.
         */
        dev->status   &= ~STAT_IFULL;
        return;
    } else if (fast_reset && ((val & 0xf0) == 0xf0)) {
        pulse_output(dev, val & 0x0f);

        dev->state     = STATE_MAIN_IBF;

        /*
           Explicitly clear IBF so that any preceding
           command is not executed.
         */
        dev->status   &= ~STAT_IFULL;
        return;
    } else if (val == 0xad) {
        /* Fast track it because of the Bochs BIOS. */
        kbc_at_log("ATkbc: disable keyboard\n");
        set_enable_kbd(dev, 0);

        dev->state     = STATE_MAIN_IBF;

        /*
           Explicitly clear IBF so that any preceding
           command is not executed.
         */
        dev->status   &= ~STAT_IFULL;
        return;
    } else if (val == 0xae) {
        /* Fast track it because of the LG MultiNet. */
        kbc_at_log("ATkbc: enable keyboard\n");
        set_enable_kbd(dev, 1);

        dev->state     = STATE_MAIN_IBF;

        /*
           Explicitly clear IBF so that any preceding
           command is not executed.
         */
        dev->status   &= ~STAT_IFULL;
        return;
    }

    dev->ib = val;
    dev->status |= STAT_IFULL;
}

static uint8_t
kbc_at_port_1_read(uint16_t port, void *priv)
{
    atkbc_t *dev     = (atkbc_t *) priv;
    uint8_t  ret     = 0xff;

    if (machine_has_flags_ex(MACHINE_PS2_KBC))
        cycles -= ISA_CYCLES(8);

    ret = dev->ob;
    dev->status &= ~STAT_OFULL;
    /* ★OS-Adapter: 게스트가 이 바이트를 «소비» 한 순간 = 게스트의 «눌린 키» 믿음이
     * 실제로 바뀌는 유일한 지점.  스캔코드 출처인 것만, 그리고 번역이 켜져 있어
     * OB 값이 set-1(교환 비트맵의 색인 공간)일 때만 반영한다. */
    if (osa_ob_is_sc && (dev->mem[0x20] & 0x40))
        osa_kbdrel_note(ret);
    osa_ob_is_sc = 0;
    /*
       TODO: IRQ is only tied to OBF on the AT KBC, on the PS/2 KBC, it is controlled by a P2 bit.
       This also means that in AT mode, the IRQ is level-triggered.
     */
    if (!(dev->misc_flags & FLAG_PS2) && (dev->irq[0] != 0xffff))
        picintclevel(1 << dev->irq[0], &dev->irq_state);
    if ((machines[machine].init == machine_at_pb410a_init) && (cpu_override_dynarec == 1))
        cpu_override_dynarec = 0;

    kbc_at_log("ATkbc: [%04X:%08X] read (%04X) = %02X\n",  CS, cpu_state.pc, port, ret);

    return ret;
}

static uint8_t
kbc_at_port_2_read(uint16_t port, void *priv)
{
    atkbc_t *dev     = (atkbc_t *) priv;
    uint8_t  ret     = 0xff;

    if (machine_has_flags_ex(MACHINE_PS2_KBC))
        cycles -= ISA_CYCLES(8);

    ret = dev->status;

    kbc_at_log("ATkbc: [%04X:%08X] read (%04X) = %02X\n",  CS, cpu_state.pc, port, ret);

    return ret;
}

static void
kbc_at_reset(void *priv)
{
    atkbc_t *dev = (atkbc_t *) priv;

    dev->status        = STAT_UNLOCKED;
    dev->mem[0x20]     = 0x01;
    dev->mem[0x20]    |= CCB_TRANSLATE;
    dev->command_phase = 0;

    /* Video Type is now handled in the machine P1 handler. */
    dev->p1 = 0xff;
    kbc_at_log("ATkbc: P1 = %02x\n", dev->p1);

    /* Disabled both the keyboard and auxiliary ports. */
    set_enable_kbd(dev, 0);
    set_enable_aux(dev, 0);

    kbc_at_queue_reset(dev);

    dev->sc_or = 0;

    dev->ami_flags = (machine_has_flags_ex(MACHINE_PS2_KBC)) ? 0x01 : 0x00;

    if (machine_has_flags_ex(MACHINE_PS2_KBC)) {
        dev->misc_flags |= FLAG_PS2;
        kbc_at_do_poll = kbc_at_poll_ps2;
        if (dev->irq[1] != 0xffff)
            picintc(1 << dev->irq[1]);
        if (dev->irq[0] != 0xffff)
            picintc(1 << dev->irq[0]);
    } else {
        kbc_at_do_poll = kbc_at_poll_at;
        if (dev->irq[0] != 0xffff)
            picintclevel(1 << dev->irq[0], &dev->irq_state);
        dev->irq_state = 0;
    }

    dev->misc_flags |= FLAG_CACHE;

    dev->p2 = 0xcd;
    if (machine_has_flags_ex(MACHINE_PS2_KBC)) {
        write_p2(dev, 0x4b);
    } else {
        /* The real thing writes CF and then AND's it with BF. */
        write_p2(dev, 0x8f);
    }

    /* Stage 1. */
    dev->status = (dev->status & 0x0f) | (dev->p1 & 0xf0);
}

static void
kbc_at_close(void *priv)
{
    atkbc_t *dev = (atkbc_t *) priv;
#ifdef OLD_CODE
    int max_ports = machine_has_flags_ex(MACHINE_PS2_KBC) ? 2 : 1;
#else
    int max_ports = 2;
#endif

    /* Stop timers. */
    timer_disable(&dev->kbc_dev_poll_timer);
    timer_disable(&dev->kbc_poll_timer);

    for (int i = 0; i < max_ports; i++) {
        if (kbc_at_ports[i] != NULL) {
            free(kbc_at_ports[i]);
            kbc_at_ports[i] = NULL;
        }
    }

    free(dev);
}

void
kbc_at_port_handler(int num, int set, uint16_t port, void *priv)
{
    atkbc_t *dev = (atkbc_t *) priv;

    if (dev->handler_enable[num] && (dev->base_addr[num] != 0x0000))
        io_removehandler(dev->base_addr[num], 1,
                         dev->handlers[num].read, NULL, NULL,
                         dev->handlers[num].write, NULL, NULL, priv);

    dev->handler_enable[num] = set;
    dev->base_addr[num]      = port;

    if (dev->handler_enable[num] && (dev->base_addr[num] != 0x0000))
        io_sethandler(dev->base_addr[num], 1,
                      dev->handlers[num].read, NULL, NULL,
                      dev->handlers[num].write, NULL, NULL, priv);
}

void
kbc_at_handler(int set, uint16_t port, void *priv)
{
    kbc_at_port_handler(0, set, port, priv);
    kbc_at_port_handler(1, set, port + 0x0004, priv);
}

void
kbc_at_set_irq(int num, uint16_t irq, void *priv)
{
    atkbc_t *dev = (atkbc_t *) priv;

    if (dev->irq[num] != 0xffff) {
        if ((num == 0) && !machine_has_flags_ex(MACHINE_PS2_KBC))
            picintclevel(1 << dev->irq[num], &dev->irq_state);
        else
            picintc(1 << dev->irq[num]);
    }

    dev->irq[num] = irq;
}

static void *
kbc_at_init(const device_t *info)
{
    atkbc_t *dev;
    int max_ports;

    dev = (atkbc_t *) calloc(1, sizeof(atkbc_t));

    dev->kblock_switch = 1;

    dev->flags = info->local;

    dev->is_asic  = !!(info->local & KBC_FLAG_IS_ASIC);
    dev->is_type2 = !!(info->local & KBC_FLAG_IS_TYPE2);

    kbc_at_reset(dev);

    dev->handlers[0].read  = kbc_at_port_1_read;
    dev->handlers[0].write = kbc_at_port_1_write;
    dev->handlers[1].read  = kbc_at_port_2_read;
    dev->handlers[1].write = kbc_at_port_2_write;

    dev->irq[0] = 1;
    dev->irq[1] = 12;

    timer_add(&dev->kbc_poll_timer, kbc_at_poll, dev, 1);
    timer_add(&dev->pulse_cb, pulse_poll, dev, 0);

    timer_add(&dev->kbc_dev_poll_timer, kbc_at_dev_poll, dev, 1);

    dev->write_cmd_data_ven = NULL;
    dev->write_cmd_ven      = NULL;

    dev->ami_revision        = '8';

    dev->award_revision      = 0x42;

    dev->chips_revision      = 0xa6;

    dev->phoenix_revision    = 0x0416;

    switch (dev->flags & KBC_VEN_MASK) {
        default:
            break;

        case KBC_VEN_SIEMENS:
        case KBC_VEN_AWARD:
        case KBC_VEN_VIA:
            if ((info->local & 0xff00) != 0x0000)
                dev->ami_revision = (info->local >> 8) & 0xff;
            if ((info->local & 0xff0000) != 0x000000)
                dev->award_revision = (info->local >> 16) & 0xff;
            dev->write_cmd_data_ven = write_cmd_data_award;
            dev->write_cmd_ven = write_cmd_award;
            break;

        case KBC_VEN_ACER:
            dev->write_cmd_ven = write_cmd_acer;
            break;

        case KBC_VEN_OLIVETTI:
            dev->write_cmd_ven = write_cmd_olivetti;
            break;

        case KBC_VEN_ALI:
            dev->ami_revision = 'F';
            dev->award_revision = 0x43;
            dev->write_cmd_data_ven = write_cmd_data_ami;
            dev->write_cmd_ven = write_cmd_ami;
            break;

        case KBC_VEN_AMI_TRIGEM:
            dev->is_green = !!(info->local & KBC_FLAG_IS_GREEN);
            dev->ami_revision = 'Z';
            dev->write_cmd_data_ven = write_cmd_data_ami;
            dev->write_cmd_ven = write_cmd_ami;
            break;

        case KBC_VEN_AMI:
        case KBC_VEN_HOLTEK:
            dev->ami_revision = (info->local >> 8) & 0xff;

            dev->write_cmd_data_ven = write_cmd_data_ami;
            dev->write_cmd_ven = write_cmd_ami;
            break;

        case KBC_VEN_UMC:
            if ((info->local & 0xff00) != 0x0000)
                dev->ami_revision = (info->local >> 8) & 0xff;
            else
                dev->ami_revision = 0x48;

            dev->write_cmd_ven = write_cmd_umc;
            break;

        case KBC_VEN_SIS:
            if ((info->local & 0xff00) != 0x0000)
                dev->ami_revision = (info->local >> 8) & 0xff;
            else
                dev->ami_revision = 0x48;

            dev->write_cmd_data_ven = write_cmd_data_sis;
            dev->write_cmd_ven = write_cmd_sis;
            break;

        case KBC_VEN_CHIPS:
            if ((info->local & 0xff00) != 0x0000)
                dev->chips_revision = (info->local >> 8) & 0xff;
            dev->write_cmd_data_ven = write_cmd_data_chips;
            dev->write_cmd_ven = write_cmd_chips;
            break;

        case KBC_VEN_PHOENIX:
            if ((info->local & 0xffff00) != 0x000000)
                dev->phoenix_revision = (info->local >> 8) & 0xffff;
            dev->write_cmd_data_ven = write_cmd_data_phoenix;
            dev->write_cmd_ven = write_cmd_phoenix;
            break;

        case KBC_VEN_QUADTEL:
            dev->write_cmd_data_ven = write_cmd_data_quadtel;
            dev->write_cmd_ven = write_cmd_quadtel;
            break;

        case KBC_VEN_TOSHIBA:
            dev->write_cmd_data_ven = write_cmd_data_toshiba;
            dev->write_cmd_ven = write_cmd_toshiba;
            break;
    }

    dev->ami_is_amikey_2 = ((dev->ami_revision >= 'H') && (dev->ami_revision < 'X')) ||
                           (dev->ami_revision == '5');
    dev->ami_is_megakey  = ((dev->ami_revision >= 'P') && (dev->ami_revision < 'X')) ||
                           (dev->ami_revision == '5');

    max_ports = 2;

    for (int i = 0; i < max_ports; i++) {
        kbc_at_ports[i] = (kbc_at_port_t *) calloc(1, sizeof(kbc_at_port_t));
        kbc_at_ports[i]->out_new = -1;
    }

    dev->ports[0] = kbc_at_ports[0];
    dev->ports[1] = kbc_at_ports[1];

    /* OS-Adapter osa_snap: 스냅샷 모듈이 쓸 KBC 인스턴스. */
    {
        extern void osa_snap_kbc_bind(void *priv);
        osa_snap_kbc_bind(dev);
    }

    /* The actual keyboard. */
    if (keyboard_type == KEYBOARD_TYPE_INTERNAL) {
        if (machine_has_flags(machine, MACHINE_KEYBOARD_JIS))
            device_add(machine_has_flags_ex(MACHINE_PS2_KBC) ? &keyboard_ps55_device :
                       &keyboard_ax_device);
        else
            device_add_params(&keyboard_at_generic_device, (void *) (uintptr_t)
                              (machine_has_flags_ex(MACHINE_PS2_KBC) ? FLAG_PS2_KBD : 0x00));
    } else
        keyboard_add_device();

    fast_reset = 0x00;

    kbc_at_handler(1, 0x0060, dev);

    return dev;
}

const device_t kbc_at_device = {
    .name          = "PC/AT Keyboard Controller",
    .internal_name = "kbc_at",
    .flags         = DEVICE_KBC,
    .local         = KBC_VEN_GENERIC,
    .init          = kbc_at_init,
    .close         = kbc_at_close,
    .reset         = kbc_at_reset,
    .available     = NULL,
    .speed_changed = NULL,
    .force_redraw  = NULL,
    .config        = NULL
};

/* ================================================================== */
/* OS-Adapter osa_snap — i8042 를 «OS Adapter 페이로드 레이아웃» 으로   */
/*                                                                     */
/* 정본 레이아웃 = OS-Adapter/src/guest/kbd/i8042.c i8042_snap_v1_t     */
/* (모듈 버전 3, §kbc-scratch).  atkbc_t 가 이 파일 안에만 있는 static  */
/* 타입이라 모듈도 여기 둔다 — 밖으로 빼려면 구조체를 헤더로 올려야     */
/* 하고, 그건 upstream rebase 를 그만큼 아프게 만든다.                  */
/*                                                                     */
/* ★두 모델의 모양이 꽤 다르다.  우리는 컨트롤러와 키보드/마우스를 한   */
/* 덩어리로 들고, 86Box 는 KBC(atkbc_t) 와 포트 장치(atkbc_dev_t) 를    */
/* 분리하고 펌웨어 인격(AMI/Award/Phoenix)까지 갖는다.  아래 매핑은     */
/* «게스트가 볼 수 있는 상태» 만 다루고, 86Box 쪽 인격/타이머/포트      */
/* 배선은 설정으로 보고 건드리지 않는다.                                */
/* ================================================================== */
#include <86box/osa_snap.h>

#pragma pack(push, 1)
typedef struct {
    uint8_t outq_buf[32];
    uint8_t outq_head;
    uint8_t outq_tail;
    uint8_t outq_count;

    uint8_t auxq_buf[32];
    uint8_t auxq_head;
    uint8_t auxq_tail;
    uint8_t auxq_count;

    uint8_t cmd_byte;
    uint8_t expecting_data;
    uint8_t pending_cmd;
    uint8_t kbd_enabled;
    uint8_t scan_set;   /* 키보드 장치의 스캔코드 셋 (1/2/3) */
    uint8_t aux_enabled;
    uint8_t auxb;

    uint8_t m_sample_rate;
    uint8_t m_resolution_cpmm;
    uint8_t m_scaling;
    uint8_t m_mode;
    uint8_t m_saved_mode;
    uint8_t m_enable;
    uint8_t m_button_status;
    int16_t m_delayed_dx;
    int16_t m_delayed_dy;
    int8_t  m_delayed_dz;
    uint8_t m_im_request;
    uint8_t m_im_mode;
    uint8_t m_expecting_param;

    uint16_t kbd_last_make;
    uint32_t kbd_delay_ms;
    uint32_t kbd_rate_ms;
    uint8_t  kbd_in_e0;

    uint8_t outb;
    uint8_t kbd_out_buf;
    uint8_t aux_out_buf;

    uint8_t ctrl_response_pending;
    uint8_t ctrl_response_val;

    uint8_t p2;

    uint8_t ram[32];
} osa_i8042_t;
#pragma pack(pop)

static atkbc_t *osa_kbc = NULL;   /* kbc_at_init 이 채운다 */

void
osa_snap_kbc_bind(void *priv)
{
    osa_kbc = (atkbc_t *) priv;
}

static uint32_t
osa_i8042_size(void)
{
    return (uint32_t) sizeof(osa_i8042_t);
}

/* 86Box 장치 큐(start/end 링, 64칸)를 우리 선형 링(32칸)으로. */
static void
osa_q_save(const atkbc_dev_t *d, uint8_t *buf, uint8_t *head, uint8_t *tail, uint8_t *count)
{
    *head = *tail = *count = 0;
    if (!d)
        return;
    uint8_t n = 0;
    for (uint8_t i = d->queue_start; (i != d->queue_end) && (n < 32);
         i = (uint8_t) ((i + 1) & 0x3f))
        buf[n++] = d->queue[i];
    *tail  = n;
    *count = n;
}

static void
osa_q_load(atkbc_dev_t *d, const uint8_t *buf, uint8_t head, uint8_t count)
{
    if (!d)
        return;
    kbc_at_dev_queue_reset(d, 1);
    for (uint8_t i = 0; i < count && i < 32; i++)
        kbc_at_dev_queue_add(d, buf[(uint8_t) ((head + i) & 0x1f)], 1);
}

static atkbc_dev_t *
osa_port_dev(int idx)
{
    if (!osa_kbc || !osa_kbc->ports[idx])
        return NULL;
    return (atkbc_dev_t *) osa_kbc->ports[idx]->priv;
}

static void
osa_i8042_save(void *buf)
{
    osa_i8042_t *s = (osa_i8042_t *) buf;
    memset(s, 0, sizeof(*s));
    if (!osa_kbc) {
        pclog("[osa_snap] ★ i8042: KBC 가 없다 — 비운 채 저장한다\n");
        return;
    }

    atkbc_dev_t *kbd = osa_port_dev(0);
    atkbc_dev_t *aux = osa_port_dev(1);

    osa_q_save(kbd, s->outq_buf, &s->outq_head, &s->outq_tail, &s->outq_count);
    osa_q_save(aux, s->auxq_buf, &s->auxq_head, &s->auxq_tail, &s->auxq_count);

    /* ★8042 내부 RAM 의 «바이트 N» 은 mem[N] 이 아니라 mem[0x20 + N] 이다.
     * 86Box 는 RAM 을 «그것을 읽는 명령 번호» 로 색인한다 — 명령 0x20-0x3F 가
     * 읽고 0x60-0x7F 가 쓰는 그 32 칸이 mem[0x20]-mem[0x3F] 다
     * (write_cmd/`mem[(command & 0x1f) + 0x20]`).  ∴ 커맨드 바이트는 mem[0x20].
     *
     * 여기서 mem[0] 을 읽던 동안 커맨드 바이트가 **늘 0** 으로 저장됐고,
     * 그 스냅샷을 OS Adapter 가 로드하면 비트 0(IRQ1 enable)이 꺼진 채
     * 재개해서 **키보드가 통째로 죽었다** — 스캔코드는 OBF 까지 올라오는데
     * IRQ1 이 영영 안 뜬다. */
    s->cmd_byte       = osa_kbc->mem[0x20];
    s->expecting_data = (uint8_t) (osa_kbc->wantdata != 0);
    s->pending_cmd    = osa_kbc->command;
    /* OS Adapter 의 kbd_enabled 는 «키보드가 컨트롤러로 스캔코드를 올릴 수
     * 있는가» 라 게이트 둘을 겸한다 — KBC 클럭 비트(커맨드 바이트 4/5)와
     * 장치 자신의 스캔 인에이블(0xF4/0xF5).  둘 다 봐야 같은 뜻이 된다.
     * 마우스 쪽은 겸하지 않는다: 클럭은 aux_enabled, 리포팅은 m_enable. */
    s->kbd_enabled    = (uint8_t) (!(osa_kbc->mem[0x20] & 0x10)
                                   && (!kbd || !kbd->scan || *kbd->scan));
    s->aux_enabled    = (uint8_t) !(osa_kbc->mem[0x20] & 0x20);
    /* 86Box 는 셋을 키보드 장치(atkbd_t)가 들고 있고 우리는 KBC 모듈이 든다.
     * 여기서는 전원투입 기본값 2 를 실어 보낸다 — 이 축을 셋 선택으로 모는
     * 실험이 생기면 그때 장치에서 읽어 온다. */
    s->scan_set       = 2;
    s->outb           = (uint8_t) ((osa_kbc->status & STAT_OFULL) != 0);
    s->auxb           = (uint8_t) ((osa_kbc->status & STAT_MFULL) != 0);
    if (s->auxb)
        s->aux_out_buf = osa_kbc->ob;
    else
        s->kbd_out_buf = osa_kbc->ob;
    s->p2 = osa_kbc->p2;

    /* 컨트롤러 자체 응답: 86Box 는 다바이트 응답용 내부 FIFO 를 쓴다. */
    if (osa_kbc->key_ctrl_queue_start != osa_kbc->key_ctrl_queue_end) {
        s->ctrl_response_pending = 1;
        s->ctrl_response_val     = osa_kbc->key_ctrl_queue[osa_kbc->key_ctrl_queue_start];
    }

    for (int i = 1; i < 32; i++)
        s->ram[i] = osa_kbc->mem[0x20 + i];

    if (kbd) {
        s->kbd_last_make = kbd->last_scan_code;
        /* typematic: 86Box 는 원본 rate 바이트를 든다.  우리 포맷은 ms 라
         * 8042 스펙 표로 푼다 (delay = (D+1)*250 ms). */
        uint8_t  a = (uint8_t) (kbd->rate & 0x1f);
        uint8_t  d = (uint8_t) ((kbd->rate >> 5) & 0x03);
        static const uint16_t base_ms[8] = { 33, 37, 42, 46, 50, 54, 58, 63 };
        s->kbd_rate_ms  = (uint32_t) base_ms[a & 7] << ((a >> 3) & 3);
        s->kbd_delay_ms = (uint32_t) (d + 1) * 250u;
    }

    if (aux) {
        /* ★마우스 장치 상태는 mouse_ps2.c 가 번역한다 — 표현이 축마다 다른
         * 필드가 여럿이고(모드 열거·해상도 인코딩·스케일링·리포팅 인에이블)
         * 그 판정에 쓰이는 상수가 전부 그 파일의 file-static 이다.  여기서
         * 생으로 옮기던 동안 STREAM(86Box 0) 이 RESET(우리 0) 으로 착륙했다. */
        osa_ps2_mouse_t m;
        osa_snap_ps2_mouse_save(aux, &m);
        s->m_sample_rate     = m.sample_rate;
        s->m_resolution_cpmm = m.resolution_cpmm;
        s->m_scaling         = m.scaling;
        s->m_mode            = m.mode;
        /* 랩 모드 이전 모드.  86Box 는 랩(MODE_ECHO)에 들어가는 명령이 없어서
         * 그 «이전» 을 들 자리도 없다 — 랩이면 파워온 모드로, 아니면 지금 모드. */
        s->m_saved_mode      = (uint8_t) ((m.mode == OSA_PS2_MODE_WRAP)
                                          ? OSA_PS2_MODE_STREAM : m.mode);
        s->m_enable          = m.enable;
        s->m_im_mode         = m.im_mode;
        s->m_expecting_param = m.expecting_param;
        /* 아래 셋은 86Box PS/2 마우스가 장치 상태로 들지 않는다(움직임과 버튼을
         * 전역 mouse_* 누산기에서 그때그때 뽑아 쓴다).  자리는 0 으로 둔다 —
         * 「호스트 입력의 지금 값」을 합성해 넣으면 저장된 순간의 사실이 아닌
         * 것이 페이로드에 들어간다. */
        s->m_button_status   = 0;
        s->m_delayed_dx      = 0;
        s->m_delayed_dy      = 0;
        s->m_delayed_dz      = 0;
    }
}

/* KBCdiag — VGAdiag / SB16diag 와 같은 역할의 대조 한 줄.
 *
 * ★왕복 게이트는 «폴 타이머가 도는가» 와 «장치 스캔이 열렸는가» 를 구조적으로 못 본다
 * (타이머는 페이로드에 없고, scan 은 장치 쪽 포인터다).  로드 전/후로 찍어 눈으로 가른다.
 * cmd_byte 비트: 0=IRQ1 enable · 1=IRQ12 enable · 4=키보드 클럭 disable · 5=마우스 클럭 disable. */
static void
osa_i8042_diag(const char *when)
{
    if (!osa_kbc) {
        pclog("[osa_snap] KBCdiag %-9s (KBC 없음)\n", when);
        return;
    }

    atkbc_dev_t   *kbd  = osa_port_dev(0);
    kbc_at_port_t *pkbd = osa_kbc->ports[0];
    kbc_at_port_t *paux = osa_kbc->ports[1];

    pclog("[osa_snap] KBCdiag %-9s cmd_byte=%02x (irq1=%d kbdclk=%s) status=%02x ob=%02x "
          "state=%d do_irq=%d wantdata=%d command=%02x p2=%02x a20key=%02x | "
          "poll=%d devpoll=%d | kbd.scan=%d kbd.out_new=%d aux.out_new=%d "
          "ctrlq=%d..%d\n",
          when, osa_kbc->mem[0x20], (osa_kbc->mem[0x20] & 0x01) ? 1 : 0,
          (osa_kbc->mem[0x20] & 0x10) ? "닫힘" : "열림",
          osa_kbc->status, osa_kbc->ob, osa_kbc->state, osa_kbc->do_irq,
          osa_kbc->wantdata, osa_kbc->command,
          osa_kbc->p2, (unsigned) mem_a20_key,
          timer_is_enabled(&osa_kbc->kbc_poll_timer),
          timer_is_enabled(&osa_kbc->kbc_dev_poll_timer),
          (kbd && kbd->scan) ? *kbd->scan : -1,
          pkbd ? pkbd->out_new : -2, paux ? paux->out_new : -2,
          osa_kbc->key_ctrl_queue_start, osa_kbc->key_ctrl_queue_end);
}

static int
osa_i8042_load(const void *buf, uint32_t size)
{
    if (size != sizeof(osa_i8042_t))
        return -1;
    if (!osa_kbc) {
        pclog("[osa_snap] ★ i8042: KBC 가 없다 — 로드를 건너뛴다\n");
        return 0;
    }
    const osa_i8042_t *s = (const osa_i8042_t *) buf;

    osa_i8042_diag("load-pre");

    atkbc_dev_t *kbd = osa_port_dev(0);
    atkbc_dev_t *aux = osa_port_dev(1);

    osa_q_load(kbd, s->outq_buf, s->outq_head, s->outq_count);
    osa_q_load(aux, s->auxq_buf, s->auxq_head, s->auxq_count);

    /* ★로드는 «자기가 대체하는 기계» 를 철거해야 한다 (D2).  장치 큐는 위에서
     * 비웠지만, 포트에는 그와 별개로 **아직 OB 로 안 올라간 한 바이트**가
     * 걸려 있다(`out_new`, -1 = 없음).  로드 직전의 이 기계는 자기 파워온
     * BAT 를 막 끝낸 참이라 거기 0xAA 가 앉아 있고, 우리 페이로드는 큐가
     * 비었다고 말한다.  안 치우면 로드 직후 그 0xAA 가 먼저 OB 로 올라가
     * **게스트의 다음 마우스 패킷이 통째로 한 바이트 밀린다.**
     *
     * 실측 2026-08-17 (tyrian-slow 교차 로드): `KBCdiag load-post` 가
     * `kbd.out_new=170 aux.out_new=170`(=0xAA)을 그대로 들고 있었고, 페이로드
     * 대조에서 우리 `auxb=00 / 스테이징 00` ↔ 86Box `auxb=01 / AA` 로 나왔다.
     * 증상은 「마우스가 벽에 붙어 다닌다」 — dy=0 인 패킷이 Y 를 155 px 움직였다
     * (패킷 3바이트를 한 칸 밀려 읽으면 그렇게 된다). */
    if (osa_kbc->ports[0]) osa_kbc->ports[0]->out_new = -1;
    if (osa_kbc->ports[1]) osa_kbc->ports[1]->out_new = -1;

    osa_kbc->mem[0x20] = s->cmd_byte;   /* §RAM 색인 — save 쪽 주석 참조 */
    osa_kbc->wantdata = s->expecting_data;
    osa_kbc->command  = s->pending_cmd;
    /* ★출력 버퍼는 «값» 이 아니라 «사건» 이다 — 필드에 꽂으면 게스트가 모른다.
     *
     * OBF 를 status 에 직접 세우면 바이트는 앉아 있는데 **IRQ 를 올리는 사람이 없다**:
     * 86Box 에서 라인을 올리는 것은 kbc_send_to_ob() 가 세우는 `do_irq` 한 방향뿐이다.
     * 그리고 폴의 기본 분기는 `!(status & STAT_OFULL)` 일 때만 키보드 스캔으로 넘어가므로,
     * 아무도 안 빼가는 OBF 는 **키보드를 영구히 죽인다**(실측 2026-08-11: 로드 후 타이핑
     * 전무, status=d1 ob=9d — 스냅샷 저장 핫키의 Ctrl 브레이크 코드가 남아 있었다).
     *
     * ∴ 하드웨어가 쓰는 경로로 다시 흘려보낸다.  D4c 「재생」 과 같은 수다.
     * ★채널은 0 을 쓴다(키보드=1 이 아니라): 우리 페이로드의 바이트는 이미 게스트가
     * 0x60 에서 읽을 최종 값이고, 채널 1 은 kbc_translate() 를 한 번 더 태운다.
     * ★PIC 모듈이 i8042 보다 먼저 로드되므로(osa_snap_devices.c 등록 순서) 여기서 올린
     * 라인은 뒤에 덮이지 않는다. */
    osa_kbc->status &= ~(STAT_OFULL | STAT_MFULL);
    osa_kbc->do_irq  = 0;
    if (s->outb)
        kbc_send_to_ob(osa_kbc, s->auxb ? s->aux_out_buf : s->kbd_out_buf,
                       s->auxb ? 2 : 0, 0x00);
    /* ★P2 는 A20 소스라 게스트가 실제로 보는 상태다.  이걸 안 되돌리면 로드
     * 직후 A20 이 저장 시점과 달라져 DOS 가 엉뚱한 주소를 만진다.
     *
     * ★래치만 놓으면 부족하다 (D4c).  게이트를 실제로 여닫는 것은 write_p2()
     * 가 그 순간 계산하는 `mem_a20_key` → `mem_a20_recalc()` → `rammask` 이고,
     * 그건 메모리 서브시스템 전역이라 컨테이너의 CPU·RAM 어디에도 없다.
     * write_p2() 를 통째로 재생할 수는 없다 — 비트 0 이 CPU 리셋 펄스라
     * 로드가 게스트를 리셋시킨다.  그래서 A20 부분만 같은 식으로 재유도한다.
     *
     * 이 결함이 여태 안 보인 이유가 이 부류의 전형이다: 지금까지의 로드는 전부
     * «이미 A20 이 열린 채 돌던 머신» 위에서 일어나 mem_a20_key 가 우연히
     * 맞았다.  부팅 자동로드(OSA_SNAP_LOAD)가 처음으로 파워온 기본값
     * (p2=0xCD, A20 닫힘) 위에 로드했고 즉시 터졌다 — JemmEx 가 랩된 주소
     * 0000:0020 에서 #UD. */
    osa_kbc->p2 = s->p2;
    if ((mem_a20_key ^ s->p2) & 0x02) {
        mem_a20_key = s->p2 & 0x02;
        mem_a20_recalc();
        flushmmucache();
    }

    osa_kbc->key_ctrl_queue_start = osa_kbc->key_ctrl_queue_end = 0;
    if (s->ctrl_response_pending) {
        osa_kbc->key_ctrl_queue[0]  = s->ctrl_response_val;
        osa_kbc->key_ctrl_queue_end = 1;
    }

    for (int i = 1; i < 32; i++)
        osa_kbc->mem[0x20 + i] = s->ram[i];

    if (kbd) {
        kbd->last_scan_code = (uint8_t) s->kbd_last_make;
        /* 키보드 자신의 스캔 인에이블(0xF4/0xF5).  클럭 비트는 위 mem[0x20]
         * 이 이미 놓았다.  한 비트를 게이트 둘로 되펴는 것은 일반적으로
         * 모호하지만 — save 가 AND 로 접었으므로 — **클럭이 열려 있는
         * 경우에만** 모호하지 않다: 그때 kbd_enabled 는 정확히 장치 게이트다.
         * 클럭이 닫혀 있으면 장치 게이트에 대해 아무것도 모르므로 손대지
         * 않는다(모르는 값을 0 으로 단정하면 게스트가 클럭을 다시 연 뒤에도
         * 키보드가 죽어 있다). */
        if (kbd->scan && !(s->cmd_byte & 0x10))
            *kbd->scan = s->kbd_enabled ? 1 : 0;
    }

    if (aux) {
        osa_ps2_mouse_t m = {
            .sample_rate     = s->m_sample_rate,
            .resolution_cpmm = s->m_resolution_cpmm,
            .scaling         = s->m_scaling,
            .mode            = s->m_mode,
            .enable          = s->m_enable,
            .im_mode         = s->m_im_mode,
            .expecting_param = s->m_expecting_param,
        };
        osa_snap_ps2_mouse_load(aux, &m);
        /* m_button_status / m_delayed_d{x,y,z} 는 받을 자리가 없다 — save 쪽
         * 주석 참조. */
    }

    /* ★상태 기계는 «들어온 머신의 것» 을 물려받으면 안 된다 — kbc_at_poll_ps2() 전체가
     * 이 값에 대한 switch 라, 로드 전 머신이 어떤 명령 중간(STATE_KBC_PARAM 등)에 있었으면
     * 복원된 게스트 위에서 그 중간을 계속 진행한다.  페이로드에 자리가 없는 값이므로
     * «모르는 값» 이지만, 물려받는 것보다 중립 대기 상태가 옳다: MAIN_IBF 는 폴이 매번
     * status 를 다시 보고 갈 곳을 정하는 자리다(0 을 단정하는 게 아니라 재유도 지점이다).
     * [[feedback_a_load_must_clean_up_the_machine_it_replaces]] */
    osa_kbc->state = STATE_MAIN_IBF;

    osa_i8042_diag("load-post");

    return 0;
}

/* ★OS-Adapter 'KBRL' — 저장한 호스트가 게스트에게 아직 갚지 않은 «키 뗌» 집합.
 *
 * 호스트 UI(콘솔/메뉴/Setup…)가 기계를 가져가면 게스트는 키가 눌린 채로 얼어붙고,
 * 사용자의 실제 뗌은 게스트에 영영 안 닿는다 — 게스트가 멈춘 동안 일어나고, 그 정지를
 * 저장했다면 파일이 쓰인 뒤에 일어난다.  그래서 저장하는 호스트가 «그때 눌려 있던 집합»
 * 을 적어 보내고, 로드한 쪽이 그대로 갚는다.
 *
 * 예전엔 이 자리에서 게스트 BDA 0040:0017 을 읽어 되유도했다.  그건 고정 주소의 게스트
 * RAM 이라 BIOS 가 키보드를 쥐고 있을 때만 의미가 있고, «호스트가 뗌을 빚졌다» 와
 * «게스트가 진짜로 키를 누르고 있다» 를 구분하지도 못한다.  판정자는 하이퍼바이저가
 * 아는 사실이어야 한다.  OS Adapter 쪽 짝: src/driver/kbd_dev.c 의 pending_release.
 *
 * 비트맵 레이아웃은 OS Adapter 의 것이 교환 스키마다 — 0..255 일반, 256..511 E0 접두,
 * 512 Pause(실기에 break 가 없어 건너뛴다). */
#define OSA_KBDREL_BYTES 65   /* 520비트: 256 + 256 + Pause 1 */

static uint8_t osa_kbdrel_pending[OSA_KBDREL_BYTES];

static uint32_t
osa_kbdrel_size(void)
{
    return OSA_KBDREL_BYTES;
}

/* ★원장 갱신 — 게스트가 0x60 에서 «소비» 한 스캔코드로만.
 *
 * 판정자는 하나다: 게스트가 실제로 읽어간 바이트.  호스트가 지금 누르고 있는 키
 * (keyboard_recv)도, 게스트 RAM 도 보지 않는다.  전자는 머신이 정지한 사이 사용자가
 * 호스트 UI 를 상대로 누른 키까지 섞이고, 후자는 BIOS 가 키보드를 쥐고 있을 때만
 * 참이다.  짝: OS Adapter 의 kbd_dev.c::kbd_dev_note_guest_scancode. */
static void
osa_kbdrel_note(uint8_t sc)
{
    static uint8_t in_e0 = 0;
    static uint8_t skip  = 0;

    if (skip)          { skip--;  return; }            /* Pause 버스트 내부 */
    if (sc == 0xe0)    { in_e0 = 1; return; }
    if (sc == 0xe1)    { skip = 5; in_e0 = 0; return; } /* E1 1D 45 E1 9D C5 */

    uint8_t  is_break = (sc & 0x80) != 0;
    uint8_t  code     = (uint8_t) (sc & 0x7f);
    unsigned idx      = (in_e0 ? 256u : 0u) + code;
    in_e0 = 0;
    if (code == 0)
        return;

    if (is_break)
        osa_kbdrel_pending[idx / 8] &= (uint8_t) ~(1u << (idx % 8));
    else
        osa_kbdrel_pending[idx / 8] |= (uint8_t)  (1u << (idx % 8));
}

/* 저장은 원장을 그대로 쓴다 — 잡을 «시점» 이 없다. */
static void
osa_kbdrel_save(void *buf)
{
    memcpy(buf, osa_kbdrel_pending, OSA_KBDREL_BYTES);
}

static int
osa_kbdrel_load(const void *buf, uint32_t size)
{
    if (size != OSA_KBDREL_BYTES)
        return -1;
    memcpy(osa_kbdrel_pending, buf, OSA_KBDREL_BYTES);
    return 0;
}

static osa_snap_ops_t osa_kbdrel_ops = {
    .name    = "kbdrel",
    .magic   = 0x4c52424bu, /* 'KBRL' */
    .version = 1,
    .size    = osa_kbdrel_size,
    .save    = osa_kbdrel_save,
    .load    = osa_kbdrel_load,
};

/* 장치 큐 «머리» 삽입 — kbc_at_dev_queue_add 의 앞쪽 짝.  링 버퍼라 start 를 하나
 * 물리면 된다.  아래 해제 재생 전용이다. */
static void
osa_kbc_dev_queue_add_front(atkbc_dev_t *dev, uint8_t val)
{
    dev->queue_start          = (uint8_t) ((dev->queue_start - 1) & dev->fifo_mask);
    dev->queue[dev->queue_start] = val;
}

/* 로드 뒤 엔진이 부른다(osa_snap.c).  집합의 break 를 키보드 장치 큐에 넣는다 —
 * 86Box 의 kbc_scan_kbd_at() 이 `!(dev->mem[0x20] & 0x10)` 로 인터페이스 정지를 이미
 * 게이트하므로, 배치를 넣어도 게스트 INT 09h 프레임을 깨지 않는다. */
void
osa_kbc_release_stuck_modifiers(void)
{
    atkbc_dev_t *kbd = osa_port_dev(0);
    if (!kbd)
        return;

    /* ★큐 «앞» 에 넣는다.  이 뗌들은 큐에 이미 들어 있는 무엇보다 앞선 시점의
     * 사실이라 게스트가 먼저 봐야 한다 — 뒤에 붙이면 `keysnap` 이 자산에 구워 둔
     * 키가 팬텀 모디파이어가 살아있는 동안 도착해 Ctrl+ENTER 로 읽히고 버려진다.
     * OS Adapter 쪽 짝: i8042_replay_release_batch().
     *
     * ★남은 갭 — OB(출력 버퍼)에 이미 실린 바이트보다는 앞설 수 없다.  우리 쪽은
     * 그 바이트를 큐로 되돌려 해결했지만, 86Box 에선 OB 값이 kbc_send_to_ob() 의
     * kbc_translate() 를 통과한 뒤라 장치 큐로 되돌리면 번역이 두 번 걸린다.
     * `keysnap` 으로 구운 자산을 이 축에서 재생할 때만 걸리는 문제다. */
    unsigned n = 0;
    for (unsigned idx = 512; idx-- > 0; ) {
        if (!((osa_kbdrel_pending[idx / 8] >> (idx % 8)) & 1))
            continue;
        uint8_t code = (uint8_t) (idx & 0xff);
        if (code == 0)
            continue;
        /* 역순으로 훑고 각 키도 «break 먼저, 그 앞에 E0» 로 밀어 넣어야
         * 최종 큐에서 E0→code 순서와 키들 사이의 오름차순이 모두 살아난다. */
        osa_kbc_dev_queue_add_front(kbd, (uint8_t) (code | 0x80));
        if (idx >= 256)
            osa_kbc_dev_queue_add_front(kbd, 0xe0);
        n++;
    }
    /* 여기서 비우지 않는다 — 내보낸 break 를 게스트가 읽으면 원장이 스스로 빈다.
     * 소비되지 않은 배치는 다음 재개에서 다시 제안된다(조용히 잊히지 않는다). */
    if (n)
        pclog("[osa_snap] resume: 저장한 호스트가 빚진 키 뗌 %u개 재생\n", n);
}

static osa_snap_ops_t osa_i8042_ops = {
    .name    = "i8042",
    .magic   = 0x32343038u, /* '8042' */
    .version = 4,           /* OS Adapter v4(+scan_set) 와 맞춤 */
    .size    = osa_i8042_size,
    .save    = osa_i8042_save,
    .load    = osa_i8042_load,
};

void
osa_snap_i8042_register(void)
{
    osa_snap_register(&osa_i8042_ops);
    osa_snap_register(&osa_kbdrel_ops);
}
