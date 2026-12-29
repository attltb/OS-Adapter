/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          MIDI device core module.
 *
 * Authors: Miran Grca, <mgrca8@gmail.com>
 *          Bit,
 *          DOSBox Team,
 *
 *          Copyright 2016-2020 Miran Grca.
 *          Copyright 2016-2020 Bit.
 *          Copyright 2008-2020 DOSBox Team.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include <86box/86box.h>
#include <86box/device.h>
#include <86box/midi.h>
#include <86box/sound.h>
#include <86box/plat.h>

#define MIDI_SYSEX_MAX_ITERATIONS 1000
#define MIDI_SYSEX_TIMEOUT_MS 5000

int        midi_output_device_current = 0;
static int midi_output_device_last    = 0;
int        midi_input_device_current  = 0;
static int midi_input_device_last     = 0;

midi_t *midi_out = NULL;
midi_t *midi_in  = NULL;

const device_t *midi_out_device = NULL;
const device_t *midi_in_device  = NULL;

midi_in_handler_t *mih_first = NULL;
midi_in_handler_t *mih_last = NULL;
midi_in_handler_t *mih_cur = NULL;

uint8_t MIDI_InSysexBuf[SYSEX_SIZE];

uint8_t MIDI_evt_len[256] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, /* 0x00 */
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, /* 0x10 */
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, /* 0x20 */
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, /* 0x30 */
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, /* 0x40 */
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, /* 0x50 */
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, /* 0x60 */
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, /* 0x70 */

    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, /* 0x80 */
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, /* 0x90 */
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, /* 0xa0 */
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, /* 0xb0 */

    2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, /* 0xc0 */
    2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, /* 0xd0 */

    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, /* 0xe0 */

    0, 2, 3, 2, 0, 0, 1, 0, 1, 0, 1, 1, 1, 0, 1, 0 /* 0xf0 */
};

typedef struct
{
    const device_t *device;
} MIDI_OUT_DEVICE, MIDI_IN_DEVICE;

static const MIDI_OUT_DEVICE midi_out_devices[] = {
    // clang-format off
    { &device_none          },
#ifdef USE_FLUIDSYNTH
    { &fluidsynth_device    },
#endif /* USE_FLUIDSYNTH */
#ifdef USE_MUNT
    { &mt32_old_device      },
    { &mt32_new_device      },
    { &cm32l_device         },
    { &cm32ln_device        },
#endif /*USE_MUNT */
#ifdef USE_OPL4ML
    { &opl4_midi_device     },
#endif /* USE_OPL4ML */
#ifdef USE_SOUNDCANVAS
    { &soundcanvas_device   },
#endif /* USE_SOUNDCANVAS */
#ifdef USE_RTMIDI
    { &rtmidi_output_device },
#endif /* USE_RTMIDI */
    { NULL                  }
    // clang-format on
};

static const MIDI_IN_DEVICE midi_in_devices[] = {
    // clang-format off
    { &device_none         },
#ifdef USE_RTMIDI
    { &rtmidi_input_device },
#endif /* USE_RTMIDI */
    { NULL                 }
    // clang-format on
};

int
midi_out_device_available(int card)
{
    if (midi_out_devices[card].device)
        return device_available(midi_out_devices[card].device);

    return 1;
}

const device_t *
midi_out_device_getdevice(int card)
{
    return midi_out_devices[card].device;
}

int
midi_out_device_has_config(int card)
{
    if (!midi_out_devices[card].device)
        return 0;
    return midi_out_devices[card].device->config ? 1 : 0;
}

const char *
midi_out_device_get_internal_name(int card)
{
    return device_get_internal_name(midi_out_devices[card].device);
}

int
midi_out_device_get_from_internal_name(char *s)
{
    int c = 0;

    while (midi_out_devices[c].device != NULL) {
        if (!strcmp(midi_out_devices[c].device->internal_name, s))
            return c;
        c++;
    }

    return 0;
}

void
midi_out_device_init(void)
{
    if ((midi_output_device_current > 0) && midi_out_devices[midi_output_device_current].device) {
        midi_out_device = midi_out_devices[midi_output_device_current].device;
        device_add(midi_out_device);
    }
    midi_output_device_last = midi_output_device_current;
}

void
midi_out_init(midi_device_t *device)
{
    midi_out = (midi_t *) calloc(1, sizeof(midi_t));

    midi_out->m_out_device = device;
}

void
midi_in_init(midi_device_t *device, midi_t **mididev)
{
    *mididev = (midi_t *) calloc(1, sizeof(midi_t));

    (*mididev)->m_in_device = device;
}

void
midi_out_close(void)
{
    if (midi_out && midi_out->m_out_device) {
        free(midi_out->m_out_device);
        midi_out->m_out_device = NULL;
    }

    if (midi_out) {
        free(midi_out);
        midi_out = NULL;
    }
}

void
midi_in_close(void)
{
    if (midi_in && midi_in->m_in_device) {
        free(midi_in->m_in_device);
        midi_in->m_in_device = NULL;
    }

    if (midi_in) {
        free(midi_in);
        midi_in = NULL;
    }
}

void
midi_poll(void)
{
    if (midi_out && midi_out->m_out_device && midi_out->m_out_device->poll)
        midi_out->m_out_device->poll();
}

void
play_msg(uint8_t *msg)
{
    if (midi_out->m_out_device->play_msg)
        midi_out->m_out_device->play_msg(msg);
}

void
play_sysex(uint8_t *sysex, unsigned int len)
{
    if (midi_out->m_out_device->play_sysex)
        midi_out->m_out_device->play_sysex(sysex, len);
}

int
midi_in_device_available(int card)
{
    if (midi_in_devices[card].device)
        return device_available(midi_in_devices[card].device);

    return 1;
}

const device_t *
midi_in_device_getdevice(int card)
{
    return midi_in_devices[card].device;
}

int
midi_in_device_has_config(int card)
{
    if (!midi_in_devices[card].device)
        return 0;
    return midi_in_devices[card].device->config ? 1 : 0;
}

const char *
midi_in_device_get_internal_name(int card)
{
    return device_get_internal_name(midi_in_devices[card].device);
}

int
midi_in_device_get_from_internal_name(char *s)
{
    int c = 0;

    while (midi_in_devices[c].device != NULL) {
        if (!strcmp(midi_in_devices[c].device->internal_name, s))
            return c;
        c++;
    }

    return 0;
}

void
midi_in_device_init(void)
{
    if ((midi_input_device_current > 0) && midi_in_devices[midi_input_device_current].device) {
        midi_in_device = midi_in_devices[midi_input_device_current].device;
        device_add(midi_in_device);
    }
    midi_input_device_last = midi_input_device_current;
}

void
midi_config_changed(void)
{
    if (midi_out_device) {
        device_close(midi_out_device);
        midi_out_device = NULL;
    }

    midi_out_close();

    if (midi_in_device) {
        device_close(midi_in_device);
        midi_in_device = NULL;
    }

    midi_in_close();

    closeal();
    inital();

    midi_out_device_init();
    midi_in_device_init();
}

void
midi_raw_out_rt_byte(uint8_t val)
{
    if (!midi_in)
        return;

    if (!midi_in->midi_realtime)
        return;

    if (!midi_in->midi_clockout && (val == 0xf8))
        return;

    midi_in->midi_cmd_r = val << 24;
    /* pclog("Play RT Byte msg\n"); */
    play_msg((uint8_t *) &midi_in->midi_cmd_r);
}

void
midi_raw_out_thru_rt_byte(uint8_t val)
{
    if (midi_in && midi_in->thruchan)
        midi_raw_out_rt_byte(val);
}

void
midi_raw_out_byte(uint8_t val)
{
    uint32_t passed_ticks;

    /* OS-Adapter osa_snap: 와이어 채널 상태의 그림자 (이 파일 끝 §MIDW).
     * ★sink 유무 검사보다 **위**다 — 그림자는 장치가 아니라 «게스트가 와이어에
     * 써 넣은 것» 을 담으므로, 출력 장치가 없어도 게스트 상태는 존재한다. */
    extern void osa_midw_feed(uint8_t b);
    osa_midw_feed(val);

    if (!midi_out || !midi_out->m_out_device)
        return;

    if (midi_out->m_out_device->write && midi_out->m_out_device->write(val))
        return;

    if (midi_out->midi_sysex_start) {
        passed_ticks = plat_get_ticks() - midi_out->midi_sysex_start;
        if (passed_ticks < midi_out->midi_sysex_delay)
            plat_delay_ms(midi_out->midi_sysex_delay - passed_ticks);
    }

    /* Test for a realtime MIDI message */
    if (val >= 0xf8) {
        midi_out->midi_rt_buf[0] = val;
        play_msg(midi_out->midi_rt_buf);
        return;
    }

    /* Test for a active sysex transfer */
    if (midi_out->midi_status == 0xf0) {
        if (!(val & 0x80)) {
            if (midi_out->midi_pos < (SYSEX_SIZE - 1))
                midi_out->midi_sysex_data[midi_out->midi_pos++] = val;
            return;
        } else {
            midi_out->midi_sysex_data[midi_out->midi_pos++] = 0xf7;

            if ((midi_out->midi_sysex_start) && (midi_out->midi_pos >= 4) && (midi_out->midi_pos <= 9) && (midi_out->midi_sysex_data[1] == 0x41) && (midi_out->midi_sysex_data[3] == 0x16)) {
                /* pclog("MIDI: Skipping invalid MT-32 SysEx MIDI message\n"); */
            } else {
                play_sysex(midi_out->midi_sysex_data, midi_out->midi_pos);
                if (midi_out->midi_sysex_start) {
                    if (midi_out->midi_sysex_data[5] == 0x7f)
                        midi_out->midi_sysex_delay = 290; /* All parameters reset */
                    else if ((midi_out->midi_sysex_data[5] == 0x10) && (midi_out->midi_sysex_data[6] == 0x00) && (midi_out->midi_sysex_data[7] == 0x04))
                        midi_out->midi_sysex_delay = 145; /* Viking Child */
                    else if ((midi_out->midi_sysex_data[5] == 0x10) && (midi_out->midi_sysex_data[6] == 0x00) && (midi_out->midi_sysex_data[7] == 0x01))
                        midi_out->midi_sysex_delay = 30; /* Dark Sun 1 */
                    else
                        midi_out->midi_sysex_delay = (unsigned int) (((double) (midi_out->midi_pos) * 1.25) / 3.125) + 2;

                    midi_out->midi_sysex_start = plat_get_ticks();
                }
            }
        }
    }

    if (val & 0x80) {
        midi_out->midi_status  = val;
        midi_out->midi_cmd_pos = 0;
        midi_out->midi_cmd_len = MIDI_evt_len[val];
        if (midi_out->midi_status == 0xf0) {
            midi_out->midi_sysex_data[0] = 0xf0;
            midi_out->midi_pos           = 1;
        }
    }

    if (midi_out->midi_cmd_len) {
        midi_out->midi_cmd_buf[midi_out->midi_cmd_pos++] = val;
        if (midi_out->midi_cmd_pos >= midi_out->midi_cmd_len) {
            play_msg(midi_out->midi_cmd_buf);
            midi_out->midi_cmd_pos = 1;
        }
    }
}

void
midi_clear_buffer(void)
{
    if (!midi_out)
        return;

    midi_out->midi_pos     = 0;
    midi_out->midi_status  = 0x00;
    midi_out->midi_cmd_pos = 0;
    midi_out->midi_cmd_len = 0;
}

void
midi_in_handler(int set, void (*msg)(void *priv, uint8_t *msg, uint32_t len), int (*sysex)(void *priv, uint8_t *buffer, uint32_t len, int abort), void *priv)
{
    midi_in_handler_t *temp = NULL;
    midi_in_handler_t *next;

    if (set) {
        /* Add MIDI IN handler. */
        if ((mih_first == NULL) && (mih_last != NULL))
            fatal("Last MIDI IN handler present with no first MIDI IN handler\n");

        if ((mih_first != NULL) && (mih_last == NULL))
            fatal("First MIDI IN handler present with no last MIDI IN handler\n");

        temp = (midi_in_handler_t *) calloc(1, sizeof(midi_in_handler_t));
        temp->msg   = msg;
        temp->sysex = sysex;
        temp->priv  = priv;

        if (mih_last == NULL)
            mih_first = mih_last = temp;
        else {
            temp->prev = mih_last;
            mih_last   = temp;
        }
    } else if ((mih_first != NULL) && (mih_last != NULL)) {
        temp = mih_first;

        while (1) {
            if (temp == NULL)
                break;

            if ((temp->msg == msg) && (temp->sysex == sysex) && (temp->priv == priv)) {
                if (temp->prev != NULL)
                    temp->prev->next = temp->next;

                if (temp->next != NULL)
                    temp->next->prev = temp->prev;

                next = temp->next;

                if (temp == mih_first) {
                    mih_first = NULL;
                    if (next == NULL)
                        mih_last = NULL;
                }

                if (temp == mih_last)
                    mih_last = NULL;

                free(temp);
                temp = next;

                if (next == NULL)
                    break;
            }
        }
    }
}

void
midi_in_handlers_clear(void)
{
    midi_in_handler_t *temp = mih_first;
    midi_in_handler_t *next;

    while (1) {
        if (temp == NULL)
            break;

        next = temp->next;
        free(temp);

        temp = next;

        if (next == NULL)
            break;
    }

    mih_first = mih_last = NULL;
}

void
midi_in_msg(uint8_t *msg, uint32_t len)
{
    midi_in_handler_t *temp = mih_first;

    while (1) {
        if (temp == NULL)
            break;

        if (temp->msg)
            temp->msg(temp->priv, msg, len);

        temp = temp->next;

        if (temp == NULL)
            break;
    }
}

static void
midi_start_sysex(uint8_t *buffer, uint32_t len)
{
    midi_in_handler_t *temp = mih_first;

    while (1) {
        if (temp == NULL)
            break;

        temp->cnt = 5;
        temp->buf = buffer;
        temp->len = len;

        temp = temp->next;

        if (temp == NULL)
            break;
    }
}

/* Returns:
    0 = All handlers have returnd 0;
    1 = There are still handlers to go. */
static int
midi_do_sysex(void)
{
    midi_in_handler_t *temp = mih_first;
    int                ret;
    int                cnt_acc = 0;

    while (1) {
        if (temp == NULL)
            break;

        /* Do nothing if the handler has a zero count. */
        if ((temp->cnt > 0) || (temp->len > 0)) {
            ret = 0;
            if (temp->sysex) {
                if (temp->cnt == 0)
                    ret = temp->sysex(temp->priv, temp->buf, 0, 0);
                else
                    ret = temp->sysex(temp->priv, temp->buf, temp->len, 0);
            }

            /* If count is 0 and length is 0, then this is just a finishing
               call to temp->sysex(), so skip this entire block. */
            if (temp->cnt > 0) {
                if (ret) {
                    /* Decrease or reset the counter. */
                    if (temp->len == ret)
                        temp->cnt--;
                    else
                        temp->cnt = 5;

                    /* Advance the buffer pointer and remember the
                       remaining length. */
                    temp->buf += (temp->len - ret);
                    temp->len = ret;
                } else {
                    /* Set count to 0 so that this handler will be
                       ignored on the next interation. */
                    temp->cnt = 0;

                    /* Reset the buffer pointer and length. */
                    temp->buf = NULL;
                    temp->len = 0;
                }

                /* If the remaining count is above zero, add it to the
                   accumulator. */
                if (temp->cnt > 0)
                    cnt_acc |= temp->cnt;
            }
        }

        temp = temp->next;

        if (temp == NULL)
            break;
    }

    /* Return 0 if all handlers have returned 0 or all the counts are otherwise 0. */
    if (cnt_acc == 0)
        return 0;
    else
        return 1;
}

void
midi_in_sysex(uint8_t *buffer, uint32_t len)
{
    int max_iterations = MIDI_SYSEX_MAX_ITERATIONS;
    int iteration_count = 0;
    uint32_t start_time = plat_get_ticks();
    uint32_t max_timeout_ms = MIDI_SYSEX_TIMEOUT_MS;

    /* Input validation */
    if (!buffer || len == 0) {
        return;
    }

    midi_start_sysex(buffer, len);

    while (iteration_count < max_iterations) {
        /* Check for timeout */
        uint32_t elapsed_time = plat_get_ticks() - start_time;
        if (elapsed_time > max_timeout_ms) {
            /* Force abort all handlers on timeout */
            midi_in_handler_t *temp = mih_first;
            while (temp != NULL) {
                if (temp->sysex) {
                    temp->sysex(temp->priv, NULL, 0, 1); /* Call with abort=1 */
                }
                temp->cnt = 0;
                temp->len = 0;
                temp = temp->next;
            }
            /* pclog("MIDI: SYSEX processing timed out after %d ms\n", elapsed_time); */
            break;
        }

        /* This will return 0 if all the handlers have either
           timed out or otherwise indicated it is time to stop. */
        if (midi_do_sysex()) {
            plat_delay_ms(5); /* msec */
            iteration_count++;
        } else {
            break;
        }
    }
}

void
midi_reset(void)
{
    if (midi_out && midi_out->m_out_device && midi_out->m_out_device->reset)
        midi_out->m_out_device->reset();
}

/* ==================================================================== */
/* OS-Adapter osa_snap — MIDI 와이어 채널 상태 (모듈 'MIDW', 244 B)      */
/*                                                                      */
/* 왜 여기 있는가.  MPU-401 모듈('MPU ')은 «칩» 을 싣는다 — UART 모드,   */
/* 큐, IRQ.  그런데 게스트가 만들어 놓은 «소리» 는 칩이 아니라 와이어에   */
/* 있다: 프로그램 체인지·볼륨·팬·피치벤드는 지나간 바이트라 칩 상태에     */
/* 남지 않는다.  그래서 이식된 스냅샷이 기본 악기로 울었다 (OS Adapter    */
/* 쪽 원인·고침: 커밋 f8ac0cda, src/guest/sound/midi_state.c).           */
/*                                                                      */
/* 레이아웃·CC 목록·복원 순서는 **OS Adapter 쪽의 것**이다 — 그게 교환    */
/* 스키마다(osa_snap.h 의 규약).  한 줄이라도 어긋나면 조용히 다른 악기가 */
/* 되므로 저쪽 파일과 나란히 놓고 고쳐라.                                */
/*                                                                      */
/* 저장은 «지나가는 바이트의 그림자» 로 만든다 — midi_raw_out_byte 가     */
/* 와이어의 유일한 통로라 거기 한 곳만 물리면 된다 (저쪽도 같은 구조:     */
/* mpu401_midi_out → midi_state_feed).                                  */
/* ==================================================================== */

#include <86box/osa_snap.h>

#define OSA_MIDW_CH  16
#define OSA_MIDW_NCC 10

/* ★순서가 의미를 가진다: 뱅크(0/32)가 배열 앞이라 복원 때 프로그램보다 먼저
 * 나간다.  뒤에 가면 뱅크가 적용되지 않는다. */
static const uint8_t osa_midw_cc[OSA_MIDW_NCC] = {
    0, 32, 1, 7, 10, 11, 64, 65, 91, 93
};

#pragma pack(push, 1)
typedef struct {
    uint8_t  program[OSA_MIDW_CH];
    uint8_t  cc[OSA_MIDW_CH][OSA_MIDW_NCC];
    uint16_t cc_seen[OSA_MIDW_CH];
    uint16_t bend[OSA_MIDW_CH];
    uint16_t prog_seen;
    uint16_t bend_seen;
} osa_midw_v1_t;
#pragma pack(pop)
_Static_assert(sizeof(osa_midw_v1_t) == 244, "MIDI wire payload must be 244 bytes");

static osa_midw_v1_t osa_midw;

static struct {
    uint8_t status; /* 러닝 스테이터스, 0 = 없음 */
    uint8_t data[2];
    uint8_t have;
    uint8_t in_sysex;
} osa_midw_pr;

static uint8_t
osa_midw_data_len(uint8_t status)
{
    switch (status & 0xf0) {
        case 0xc0:
        case 0xd0:
            return 1; /* Program Change, Channel Pressure */
        default:
            return 2;
    }
}

static void
osa_midw_apply(void)
{
    uint8_t ch = osa_midw_pr.status & 0x0f;
    uint8_t d0 = osa_midw_pr.data[0];
    uint8_t d1 = osa_midw_pr.data[1];

    switch (osa_midw_pr.status & 0xf0) {
        case 0xb0: /* Control Change */
            for (uint8_t i = 0; i < OSA_MIDW_NCC; i++)
                if (osa_midw_cc[i] == d0) {
                    osa_midw.cc[ch][i] = d1;
                    osa_midw.cc_seen[ch] |= (uint16_t) (1u << i);
                    break;
                }
            break;
        case 0xc0: /* Program Change */
            osa_midw.program[ch] = d0;
            osa_midw.prog_seen |= (uint16_t) (1u << ch);
            break;
        case 0xe0: /* Pitch Bend */
            osa_midw.bend[ch] = (uint16_t) ((uint16_t) d0 | ((uint16_t) d1 << 7));
            osa_midw.bend_seen |= (uint16_t) (1u << ch);
            break;
        default: /* 노트·애프터터치는 «울리는 것» — 안 담는다 */
            break;
    }
}

/* 와이어에 나가는 모든 바이트가 여기를 지난다 (midi_raw_out_byte 의 첫 줄). */
void
osa_midw_feed(uint8_t b)
{
    /* 시스템 실시간(0xf8~0xff)은 아무 데나 끼어들 수 있고 러닝 스테이터스도
     * SysEx 도 건드리지 않는다 (MIDI 규격). */
    if (b >= 0xf8)
        return;

    if (b == 0xf0) {
        osa_midw_pr.in_sysex = 1;
        osa_midw_pr.status   = 0;
        osa_midw_pr.have     = 0;
        return;
    }
    if (b == 0xf7) {
        osa_midw_pr.in_sysex = 0;
        return;
    }
    if (osa_midw_pr.in_sysex) {
        if (b >= 0x80)
            osa_midw_pr.in_sysex = 0; /* 다른 스테이터스가 SysEx 를 끊는다 */
        else
            return;
    }

    if (b >= 0x80) {
        if (b >= 0xf0) { /* 시스템 커먼: 러닝 취소 */
            osa_midw_pr.status = 0;
            osa_midw_pr.have   = 0;
            return;
        }
        osa_midw_pr.status = b;
        osa_midw_pr.have   = 0;
        return;
    }

    if (!osa_midw_pr.status)
        return; /* 러닝 스테이터스 없음 — 버린다 */
    if (osa_midw_pr.have < 2)
        osa_midw_pr.data[osa_midw_pr.have] = b;
    osa_midw_pr.have++;
    if (osa_midw_pr.have >= osa_midw_data_len(osa_midw_pr.status)) {
        osa_midw_apply();
        osa_midw_pr.have = 0; /* 러닝 스테이터스는 살아 있다 */
    }
}

static uint32_t
osa_midw_size(void)
{
    return (uint32_t) sizeof(osa_midw_v1_t);
}

static void
osa_midw_save(void *buf)
{
    memcpy(buf, &osa_midw, sizeof(osa_midw));
}

static int
osa_midw_load(const void *buf, uint32_t size)
{
    if (size != sizeof(osa_midw_v1_t))
        return -1;
    memcpy(&osa_midw, buf, sizeof(osa_midw));
    osa_midw_pr.status   = 0;
    osa_midw_pr.have     = 0;
    osa_midw_pr.in_sysex = 0;

    /* ★sink 가 없으면 복원 바이트는 조용히 사라진다.  침묵을 「복원했다」로
     * 읽지 않도록 말해 준다 (MPU 모듈의 «이 기계엔 MPU 가 없다» 와 같은 자리). */
    if (!midi_out || !midi_out->m_out_device) {
        pclog("[osa_snap] MIDW 페이로드가 있는데 MIDI out 장치가 없다 — 건너뜀\n");
        return 0;
    }

    uint32_t np = 0;
    uint32_t nc = 0;
    for (uint8_t ch = 0; ch < OSA_MIDW_CH; ch++) {
        /* ★먼저 정리한다.  로드 순간 울리고 있던 노트를 «복원» 하면 끄는 사람이
         * 없어 영원히 울린다.  실기 시퀀서의 상태 덤프도 같은 순서다. */
        midi_raw_out_byte((uint8_t) (0xb0 | ch));
        midi_raw_out_byte(120);
        midi_raw_out_byte(0); /* All Sound Off */
        midi_raw_out_byte((uint8_t) (0xb0 | ch));
        midi_raw_out_byte(123);
        midi_raw_out_byte(0); /* All Notes Off */

        /* 게스트가 «건드린 것만» 되돌린다.  안 건드린 채널에 기본값을 밀어 넣으면
         * 그건 복원이 아니라 우리가 만든 상태다. */
        for (uint8_t i = 0; i < OSA_MIDW_NCC; i++)
            if (osa_midw.cc_seen[ch] & (1u << i)) {
                midi_raw_out_byte((uint8_t) (0xb0 | ch));
                midi_raw_out_byte(osa_midw_cc[i]);
                midi_raw_out_byte(osa_midw.cc[ch][i]);
                nc++;
            }
        if (osa_midw.prog_seen & (1u << ch)) { /* 뱅크 뒤에 와야 적용된다 */
            midi_raw_out_byte((uint8_t) (0xc0 | ch));
            midi_raw_out_byte(osa_midw.program[ch]);
            np++;
        }
        if (osa_midw.bend_seen & (1u << ch)) {
            midi_raw_out_byte((uint8_t) (0xe0 | ch));
            midi_raw_out_byte((uint8_t) (osa_midw.bend[ch] & 0x7f));
            midi_raw_out_byte((uint8_t) ((osa_midw.bend[ch] >> 7) & 0x7f));
        }
    }

    pclog("[osa_snap] MIDW <- 프로그램 %u 채널, 컨트롤러 %u 개\n", np, nc);
    return 0;
}

static osa_snap_ops_t osa_midw_ops = {
    .name        = "midiw",
    .magic       = 0x5749444du, /* 'MIDW' */
    .version     = 1,
    .size        = osa_midw_size,
    .fingerprint = NULL,
    .save        = osa_midw_save,
    .load        = osa_midw_load,
};

void
osa_snap_midiw_register(void)
{
    osa_snap_register(&osa_midw_ops);
}
