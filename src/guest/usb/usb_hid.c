/*
 * USB HID keyboard and mouse (boot-interface devices) — DESIGN-P4-CLASS §3 U4.
 *
 * Reference: HID 1.11 (docs/ref/datasheets/USB-HID-1.11) — boot protocol
 * (Appendix B), class requests (§7.2); QEMU hw/usb/dev-hid.c + hw/input/hid.c
 * (MIT) for the descriptors, the report formats, the Set-1 → usage table and
 * the keyboard state machine; Bochs iodev/usb/usb_hid.cc for honouring the
 * boot protocol (QEMU stores SET_PROTOCOL but always sends the report form —
 * a boot-protocol mouse gets 3 bytes, Bochs/HID 1.11 B.2).
 *
 * ── 입력이 들어오는 길 ─────────────────────────────────────────────────
 * 호스트 키보드는 kbd_dev 의 Set 1 스캔코드 바이트열 (E0 · E1 접두 그대로) 을 그대로
 * 먹는다.  QEMU 의 hid 도 똑같이 스캔코드 바이트를 큐에 쌓고, 보고 하나마다 하나를
 * 상태기 (hid_keyboard_process_keycode) 로 사용 코드로 바꾼다 — 그 상태기를 옮겼다.
 * 마우스는 mouse_dev 의 변위 (X 오른쪽 +, Y 아래 +, 휠 위 + — HID 와 같은 부호) 를
 * QEMU 처럼 큐에 쌓고, 버튼이 안 바뀐 연속 이동은 하나로 합친다.
 *
 * 호스트 입력 하나는 게스트 PS/2 «또는» USB 로 간다 (둘 다 아님): USB 키보드가
 * 꽂히면 input_router 의 키보드 드레인이 이쪽으로, 마우스면 마우스 드레인이 이쪽으로
 * 바뀐다 (i8042 는 그 입력을 못 본다).  BIOS · DOS 는 SeaBIOS 의 USB HID 드라이버
 * (INT 16h · INT 15h C2) 로 받는다 — 60h/64h 를 직접 치는 프로그램은 못 본다 (그 시절
 * 레거시 에뮬이 없는 보드와 같음).
 *
 * ── 장치 정체 ─────────────────────────────────────────────────────────
 * VID:PID = QEMU 의 0627:0001 (Windows 게스트에서 오래 검증된 값) · bcdDevice 로 키보드/
 * 마우스를 가른다 · 전속 (full speed) · 문자열은 우리 것.
 */

#include <pthread.h>
#include <stdlib.h>   /* getenv — HID_LAT */
#include <string.h>
#include "guest/usb/usb_hid.h"
#include "guest/usb/usb_core.h"
#include "guest/quiesce.h"
#include "driver/kbd_dev.h"
#include "driver/mouse_dev.h"
#include "driver/input_router.h"
#include "driver/input_sink.h"
#include "config/setup_cfg.h"   /* SETUP_USB_PORTS */
#include "tools/gtime.h"
#include "tools/tsc.h"
#include "tools/serial.h"
#include "tools/debug/debug_printf.h"
#include "tools/snapshot.h"

#define HID_KEYBOARD  1
#define HID_MOUSE     2

#define QUEUE_LENGTH  16
#define QUEUE_MASK    (QUEUE_LENGTH - 1)

#define HID_GET_REPORT    (ClassInterfaceRequest    | 0x01)
#define HID_GET_IDLE      (ClassInterfaceRequest    | 0x02)
#define HID_GET_PROTOCOL  (ClassInterfaceRequest    | 0x03)
#define HID_SET_REPORT    (ClassInterfaceOutRequest | 0x09)
#define HID_SET_IDLE      (ClassInterfaceOutRequest | 0x0a)
#define HID_SET_PROTOCOL  (ClassInterfaceOutRequest | 0x0b)

#define USB_DT_HID     0x21
#define USB_DT_REPORT  0x22

typedef struct { INT32 xdx, ydy, dz; UINT8 buttons; } ptr_event_t;

typedef struct {
    usb_func_t f;                     /* MUST be first */
    int        kind;
    int        nth;                   /* which serial number (hid_setup) */
    UINT8      protocol;              /* 0 = boot · 1 = report (HID 1.11 §7.2.6: default report) */
    UINT8      idle;                  /* SET_IDLE duration, 4 ms units (0 = only on change) */
    UINT64     idle_due;              /* guest_now() of the next idle report */
    UINT32     head, n;               /* event queue */
    /* keyboard */
    UINT8      keycodes[QUEUE_LENGTH];
    UINT16     modifiers;             /* bits 0-7 = report byte · 8/9 = E0 / E1 state */
    UINT8      key[16];
    UINT8      keys;
    UINT8      leds;
    BOOLEAN    force_report;          /* §hid-release — send the (released) state once */
    /* mouse */
    ptr_event_t ptr[QUEUE_LENGTH];
} hid_dev_t;

static pthread_mutex_t hid_mtx = PTHREAD_MUTEX_INITIALIZER;
/* §in-sink — one instance per root port: each is fed by its own sink queue
 * (driver/input_sink.h), so the two ports can carry two different host
 * keyboards / mice (DESIGN-P4-CLASS U7, 2026-11-27 user). */
#define HID_PORTS SETUP_USB_PORTS        /* P3b — the board's four · §7A E1 — the USB 2.0 card's four more */
static hid_dev_t  g_hid[HID_PORTS];

/* HID_LAT=1 — §hid-lat (12-07 · 진단): 키보드 스캔코드가 이 장치 큐에 들어온 때 → 게스트 IN 이 그것을 보고로 가져간 때 (호스트 µs) ·
 * 그 사이 IN 폴링 간격.  키 번짐 (리눅스 게스트 소프트 반복 — 떼기 보고가 250 ms 넘게 늦으면) 이 «게스트가 안 조름» 인지 «조르는데 큐가
 * 늦게 참» 인지 가른다.  스냅샷 바깥 (구조체를 안 건드림). */
static int    g_lat_on = -1;
static UINT64 g_lat_q[HID_PORTS][QUEUE_LENGTH], g_lat_poll[HID_PORTS], g_lat_maxgap[HID_PORTS], g_lat_npoll[HID_PORTS];
static BOOLEAN lat_on(void) { if (g_lat_on < 0) { const char *e = getenv("HID_LAT"); g_lat_on = e && *e == '1'; } return g_lat_on > 0; }
static BOOLEAN    g_hid_on[HID_PORTS];

/* ------------------------------------------------------------------ */
/* Descriptors                                                          */
/* ------------------------------------------------------------------ */

/* ★Serial numbers differ per kind (QEMU's values).  With VID:PID shared, a
 * serial is what tells the two apart to a host that keys devices by
 * VID/PID/serial — one string for both made Win98 SE see the keyboard on port 2
 * as the mouse it already knew, and never enumerate a keyboard (U4, 11-27). */
/* A second (third, fourth) keyboard (mouse) — another port — has its own serial for
 * the same reason (§in-sink); the first keeps QEMU's, which guests already installed
 * know, and the second keeps the U7 value. */
enum { STR_MANUFACTURER = 1, STR_PRODUCT_KBD, STR_PRODUCT_MOUSE, STR_SERIAL_KBD, STR_SERIAL_MOUSE,
       STR_SERIAL_KBD2, STR_SERIAL_MOUSE2, STR_SERIAL_KBD3, STR_SERIAL_MOUSE3,
       STR_SERIAL_KBD4, STR_SERIAL_MOUSE4, STR_SERIAL_KBD5, STR_SERIAL_MOUSE5, STR_SERIAL_KBD6, STR_SERIAL_MOUSE6,
       STR_SERIAL_KBD7, STR_SERIAL_MOUSE7, STR_SERIAL_KBD8, STR_SERIAL_MOUSE8, STR_COUNT };
static const char *const hid_strings[STR_COUNT] = {
    NULL, "OS Adapter", "OS Adapter USB Keyboard", "OS Adapter USB Mouse", "68284", "89126", "68285", "89127",
    "68286", "89128", "68287", "89129", "68288", "89130", "68289", "89131", "68290", "89132", "68291", "89133",
};

#define DEV_DESC(prod, bcd, ser) { \
    18, 0x01, 0x10, 0x01,   /* bcdUSB 1.10 */ \
    0x00, 0x00, 0x00, 8,    /* class per interface · EP0 max packet 8 */ \
    0x27, 0x06, 0x01, 0x00, /* idVendor 0627 · idProduct 0001 (QEMU) */ \
    (bcd), 0x00,            /* bcdDevice: 1 = keyboard · 2 = mouse */ \
    STR_MANUFACTURER, (prod), (ser), 1 }

static const UINT8 kbd_dev_desc[HID_PORTS][18]   = { DEV_DESC(STR_PRODUCT_KBD, 0x01, STR_SERIAL_KBD),
                                                     DEV_DESC(STR_PRODUCT_KBD, 0x01, STR_SERIAL_KBD2),
                                                     DEV_DESC(STR_PRODUCT_KBD, 0x01, STR_SERIAL_KBD3),
                                                     DEV_DESC(STR_PRODUCT_KBD, 0x01, STR_SERIAL_KBD4),
                                                     DEV_DESC(STR_PRODUCT_KBD, 0x01, STR_SERIAL_KBD5),
                                                     DEV_DESC(STR_PRODUCT_KBD, 0x01, STR_SERIAL_KBD6),
                                                     DEV_DESC(STR_PRODUCT_KBD, 0x01, STR_SERIAL_KBD7),
                                                     DEV_DESC(STR_PRODUCT_KBD, 0x01, STR_SERIAL_KBD8) };
static const UINT8 mouse_dev_desc[HID_PORTS][18] = { DEV_DESC(STR_PRODUCT_MOUSE, 0x02, STR_SERIAL_MOUSE),
                                                     DEV_DESC(STR_PRODUCT_MOUSE, 0x02, STR_SERIAL_MOUSE2),
                                                     DEV_DESC(STR_PRODUCT_MOUSE, 0x02, STR_SERIAL_MOUSE3),
                                                     DEV_DESC(STR_PRODUCT_MOUSE, 0x02, STR_SERIAL_MOUSE4),
                                                     DEV_DESC(STR_PRODUCT_MOUSE, 0x02, STR_SERIAL_MOUSE5),
                                                     DEV_DESC(STR_PRODUCT_MOUSE, 0x02, STR_SERIAL_MOUSE6),
                                                     DEV_DESC(STR_PRODUCT_MOUSE, 0x02, STR_SERIAL_MOUSE7),
                                                     DEV_DESC(STR_PRODUCT_MOUSE, 0x02, STR_SERIAL_MOUSE8) };

/* QEMU qemu_keyboard_hid_report_descriptor (63 bytes) — the boot layout. */
static const UINT8 kbd_report_desc[] = {
    0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x75, 0x01, 0x95, 0x08, 0x05, 0x07,
    0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01, 0x81, 0x02, 0x95, 0x01,
    0x75, 0x08, 0x81, 0x01, 0x95, 0x05, 0x75, 0x01, 0x05, 0x08, 0x19, 0x01,
    0x29, 0x05, 0x91, 0x02, 0x95, 0x01, 0x75, 0x03, 0x91, 0x01, 0x95, 0x06,
    0x75, 0x08, 0x15, 0x00, 0x25, 0xff, 0x05, 0x07, 0x19, 0x00, 0x29, 0xff,
    0x81, 0x00, 0xc0,
};
/* QEMU qemu_mouse_hid_report_descriptor (52 bytes) — 5 buttons, X, Y, wheel. */
static const UINT8 mouse_report_desc[] = {
    0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x01, 0xa1, 0x00, 0x05, 0x09,
    0x19, 0x01, 0x29, 0x05, 0x15, 0x00, 0x25, 0x01, 0x95, 0x05, 0x75, 0x01,
    0x81, 0x02, 0x95, 0x01, 0x75, 0x03, 0x81, 0x01, 0x05, 0x01, 0x09, 0x30,
    0x09, 0x31, 0x09, 0x38, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x03,
    0x81, 0x06, 0xc0, 0xc0,
};

#define CFG_DESC(proto, rdlen, mps) { \
    /* configuration */ 9, 0x02, 34, 0, 1, 1, 0, 0xA0 /* bus powered · remote wakeup */, 50, \
    /* interface */     9, 0x04, 0, 0, 1, 0x03 /* HID */, 0x01 /* boot */, (proto), 0, \
    /* HID */           9, USB_DT_HID, 0x11, 0x01, 0, 1, USB_DT_REPORT, (rdlen), 0, \
    /* endpoint 1 IN */ 7, 0x05, 0x81, 0x03 /* interrupt */, (mps), 0, 10 /* ms */ }

static const UINT8 kbd_cfg_desc[34]   = CFG_DESC(0x01, sizeof(kbd_report_desc), 8);
static const UINT8 mouse_cfg_desc[34] = CFG_DESC(0x02, sizeof(mouse_report_desc), 4);

/* ------------------------------------------------------------------ */
/* Keyboard (QEMU hid.c)                                                */
/* ------------------------------------------------------------------ */

/* Indices are Set-1 codes; above 0x80 = after 0xE0 (or the E1 1D sequence).
 * Values are HID Usage Table codes.  QEMU hid_usage_keys, but for 71 · 72: 한자 = LANG2 · 한/영 = LANG1
 * (§kbd-korean — QEMU has none there). */
static const UINT8 hid_usage_keys[0x100] = {
    0x00, 0x29, 0x1e, 0x1f, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x2d, 0x2e, 0x2a, 0x2b,
    0x14, 0x1a, 0x08, 0x15, 0x17, 0x1c, 0x18, 0x0c, 0x12, 0x13, 0x2f, 0x30, 0x28, 0xe0, 0x04, 0x16,
    0x07, 0x09, 0x0a, 0x0b, 0x0d, 0x0e, 0x0f, 0x33, 0x34, 0x35, 0xe1, 0x31, 0x1d, 0x1b, 0x06, 0x19,
    0x05, 0x11, 0x10, 0x36, 0x37, 0x38, 0xe5, 0x55, 0xe2, 0x2c, 0x39, 0x3a, 0x3b, 0x3c, 0x3d, 0x3e,
    0x3f, 0x40, 0x41, 0x42, 0x43, 0x53, 0x47, 0x5f, 0x60, 0x61, 0x56, 0x5c, 0x5d, 0x5e, 0x57, 0x59,
    0x5a, 0x5b, 0x62, 0x63, 0x46, 0x00, 0x64, 0x44, 0x45, 0x68, 0x69, 0x6a, 0x6b, 0x6c, 0x6d, 0x6e,
    0xe8, 0xe9, 0x71, 0x72, 0x73, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x85, 0x00, 0x00, 0x00, 0x00,
    0x88, 0x91, 0x90, 0x87, 0x00, 0x00, 0x00, 0x00, 0x00, 0x8a, 0x00, 0x8b, 0x00, 0x89, 0xe7, 0x65,

    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x58, 0xe4, 0x00, 0x00,
    0x7f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x81, 0x00,
    0x80, 0x00, 0x00, 0x00, 0x00, 0x54, 0x00, 0x46, 0xe6, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x48, 0x48, 0x4a, 0x52, 0x4b, 0x00, 0x50, 0x00, 0x4f, 0x00, 0x4d,
    0x51, 0x4e, 0x49, 0x4c, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xe3, 0xe7, 0x65, 0x66, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static void kbd_process_keycode(hid_dev_t *hs)
{
    if (hs->n == 0) return;
    UINT32 slot = hs->head & QUEUE_MASK;
    hs->head++; hs->n--;
    UINT8 keycode = hs->keycodes[slot];
    UINT8 key = keycode & 0x7f;
    UINT8 index = (UINT8)(key | ((hs->modifiers & (1 << 8)) >> 1));
    UINT8 hid_code = hid_usage_keys[index];
    hs->modifiers &= (UINT16)~(1 << 8);

    switch (hid_code) {
    case 0x00:
        return;
    case 0xe0:
        if (hs->modifiers & (1 << 9)) {
            /* E1 1D …: the second half of the Pause sequence — drop bit 9,
             * set bit 8 so the code after 1D reads the upper table. */
            hs->modifiers ^= (1 << 8) | (1 << 9);
            return;
        }
        __attribute__((fallthrough));   /* Ctrl_L */
    case 0xe1: case 0xe2: case 0xe3: case 0xe4: case 0xe5: case 0xe6: case 0xe7:
        if (keycode & 0x80) {                 /* modifier release */
            hs->modifiers &= (UINT16)~(1 << (hid_code & 0x0f));
            return;
        }
        __attribute__((fallthrough));
    case 0xe8: case 0xe9:
        /* modifier press · or the E0 (bit 8) / E1 (bit 9) prefix state */
        hs->modifiers |= (UINT16)(1 << (hid_code & 0x0f));
        return;
    default:
        break;
    }

    int i;
    if (keycode & 0x80) {                     /* release */
        for (i = hs->keys - 1; i >= 0; i--)
            if (hs->key[i] == hid_code) {
                hs->key[i] = hs->key[--hs->keys];
                hs->key[hs->keys] = 0;
                break;
            }
    } else {                                  /* press */
        for (i = hs->keys - 1; i >= 0; i--)
            if (hs->key[i] == hid_code) break;
        if (i < 0 && hs->keys < sizeof(hs->key)) hs->key[hs->keys++] = hid_code;
    }
}

static int kbd_poll(hid_dev_t *hs, UINT8 *buf, int len)
{
    if (len < 2) return 0;
    kbd_process_keycode(hs);
    int n = len < 8 ? len : 8;
    buf[0] = (UINT8)hs->modifiers;
    buf[1] = 0;
    for (int i = 2; i < n; i++)
        buf[i] = hs->keys > 6 ? 0x01 /* ErrorRollOver */ : hs->key[i - 2];
    return n;
}

/* ------------------------------------------------------------------ */
/* Mouse (QEMU hid_pointer_*)                                          */
/* ------------------------------------------------------------------ */

static INT32 clamp127(INT32 v) { return v < -127 ? -127 : v > 127 ? 127 : v; }

/* One mouse_dev report → the queue, merging pure motion into the previous
 * entry the guest has not seen yet (hid_pointer_sync). */
static void mouse_push(hid_dev_t *hs, INT32 dx, INT32 dy, INT32 dz, UINT8 buttons)
{
    if (hs->n > 0) {
        ptr_event_t *prev = &hs->ptr[(hs->head + hs->n - 1) & QUEUE_MASK];
        if (prev->buttons == buttons) {
            prev->xdx += dx; prev->ydy += dy; prev->dz += dz;
            return;
        }
    }
    if (hs->n >= QUEUE_LENGTH - 1) {          /* full: keep the newest buttons */
        hs->ptr[(hs->head + hs->n - 1) & QUEUE_MASK].buttons = buttons;
        return;
    }
    ptr_event_t *e = &hs->ptr[(hs->head + hs->n) & QUEUE_MASK];
    e->xdx = dx; e->ydy = dy; e->dz = dz; e->buttons = buttons;
    hs->n++;
}

static int mouse_poll(hid_dev_t *hs, UINT8 *buf, int len)
{
    /* Empty queue: the last state again, no motion. */
    UINT32 index = hs->n ? hs->head : hs->head - 1;
    ptr_event_t *e = &hs->ptr[index & QUEUE_MASK];
    INT32 dx = clamp127(e->xdx), dy = clamp127(e->ydy), dz = clamp127(e->dz);
    if (hs->n) {
        e->xdx -= dx; e->ydy -= dy; e->dz -= dz;
        if (!e->xdx && !e->ydy && !e->dz) { hs->head++; hs->n--; }
    }
    UINT8 r[4] = { (UINT8)(e->buttons & 0x1F), (UINT8)dx, (UINT8)dy, (UINT8)dz };
    int n = hs->protocol == 0 ? 3 : 4;        /* boot protocol: buttons, X, Y (HID 1.11 B.2) */
    if (n > len) n = len;
    for (int i = 0; i < n; i++) buf[i] = r[i];
    return n;
}

/* ------------------------------------------------------------------ */
/* Device hooks                                                         */
/* ------------------------------------------------------------------ */

static void idle_arm(hid_dev_t *hs)
{
    hs->idle_due = hs->idle ? guest_now() + (UINT64)hs->idle * 4000u * tsc_per_us : 0;
}

static BOOLEAN has_events(hid_dev_t *hs)
{
    if (hs->n > 0 || hs->force_report) return TRUE;
    return hs->idle && guest_now() >= hs->idle_due;   /* idle report due (HID 1.11 §7.2.4) */
}

static int hid_control(usb_func_t *f, int request, int value, int index, int length, UINT8 *data)
{
    hid_dev_t *hs = (hid_dev_t *)f;
    (void)index;
    switch (request) {
    case InterfaceRequest | USB_REQ_GET_DESCRIPTOR: {
        const UINT8 *d; int n;
        if ((value >> 8) == USB_DT_REPORT) {
            d = hs->kind == HID_KEYBOARD ? kbd_report_desc : mouse_report_desc;
            n = hs->kind == HID_KEYBOARD ? (int)sizeof(kbd_report_desc) : (int)sizeof(mouse_report_desc);
        } else if ((value >> 8) == USB_DT_HID) {
            d = f->cfg_desc + 18; n = 9;      /* the class descriptor inside the configuration */
        } else return -1;
        for (int i = 0; i < n; i++) data[i] = d[i];
        return n;
    }
    case HID_GET_REPORT:
        return hs->kind == HID_KEYBOARD ? kbd_poll(hs, data, length) : mouse_poll(hs, data, length);
    case HID_SET_REPORT:
        if (hs->kind != HID_KEYBOARD) return -1;
        if (length > 0) hs->leds = data[0];   /* Num · Caps · Scroll · Compose · Kana */
        return 0;
    case HID_GET_PROTOCOL:
        data[0] = hs->protocol;
        return 1;
    case HID_SET_PROTOCOL:
        hs->protocol = (UINT8)(value & 1);
        return 0;
    case HID_GET_IDLE:
        data[0] = hs->idle;
        return 1;
    case HID_SET_IDLE:
        hs->idle = (UINT8)(value >> 8);
        idle_arm(hs);
        return 0;
    default:
        return -1;
    }
}

static void hid_data(usb_func_t *f, usb_packet_t *p)
{
    hid_dev_t *hs = (hid_dev_t *)f;
    if (p->pid != USB_TOKEN_IN || p->ep != 1) { p->status = USB_RET_STALL; return; }
    if (hs->kind == HID_KEYBOARD && lat_on()) {
        const int pi = (int)(hs - g_hid);
        const UINT64 now = tsc_rdtsc(), gap = g_lat_poll[pi] ? tsc_to_us(now - g_lat_poll[pi]) : 0;
        g_lat_poll[pi] = now; g_lat_npoll[pi]++;
        if (gap > g_lat_maxgap[pi]) g_lat_maxgap[pi] = gap;
        if (hs->n > 0) {
            const UINT64 q = tsc_to_us(now - g_lat_q[pi][hs->head & QUEUE_MASK]);
            serial_printf("[hid-lat] sc %x · 큐에서 %lu µs · 큐 %u · 앞 IN 간격 %lu µs · 그 사이 최대 간격 %lu µs (IN %lu 번)\n",
                          (UINT64)hs->keycodes[hs->head & QUEUE_MASK], q, (UINT64)hs->n, gap, g_lat_maxgap[pi], g_lat_npoll[pi]);
            g_lat_maxgap[pi] = 0; g_lat_npoll[pi] = 0;
        }
    }
    if (!has_events(hs)) { p->status = USB_RET_NAK; return; }
    idle_arm(hs);
    hs->force_report = FALSE;
    int n = hs->kind == HID_KEYBOARD ? kbd_poll(hs, p->buf, p->len) : mouse_poll(hs, p->buf, p->len);
    p->actual = (UINT16)n;
    debug_printf(DBG_CLS_USB, "[%a] report %x %x %x %x (n=%d proto=%d)\n", f->name,
                 (UINT64)p->buf[0], (UINT64)(n > 1 ? p->buf[1] : 0), (UINT64)(n > 2 ? p->buf[2] : 0),
                 (UINT64)(n > 3 ? p->buf[3] : 0), (INT64)n, (INT64)hs->protocol);
}

static void hid_reset(usb_func_t *f)
{
    hid_dev_t *hs = (hid_dev_t *)f;
    hs->protocol = 1;
    /* HID 1.11 §7.2.4: «the recommended default idle rate … is 500 ms for
     * keyboards (delay before first repeat rate) and infinity for joysticks
     * and mice». */
    hs->idle = hs->kind == HID_KEYBOARD ? 125 : 0;
    idle_arm(hs);
    hs->head = hs->n = 0;
    hs->modifiers = 0; hs->keys = 0; hs->leds = 0;
    for (int i = 0; i < 16; i++) hs->key[i] = 0;
    for (int i = 0; i < QUEUE_LENGTH; i++) hs->ptr[i] = (ptr_event_t){ 0, 0, 0, 0 };
}

/* The whole device under one lock: the input thread fills the queues, the
 * vCPU's frame timer drains them through handle_packet. */
static void hid_handle_packet_locked(usb_device_t *d, usb_packet_t *p);
static void (*core_handle_packet)(usb_device_t *, usb_packet_t *);
static void (*core_reset)(usb_device_t *);

static void hid_handle_packet_locked(usb_device_t *d, usb_packet_t *p)
{
    pthread_mutex_lock(&hid_mtx);
    core_handle_packet(d, p);
    pthread_mutex_unlock(&hid_mtx);
}

static void hid_reset_locked(usb_device_t *d)
{
    pthread_mutex_lock(&hid_mtx);
    core_reset(d);
    pthread_mutex_unlock(&hid_mtx);
}

static void hid_setup(hid_dev_t *hs, int kind, int nth)
{
    memset(hs, 0, sizeof *hs);
    hs->kind = kind;
    hs->nth  = nth;
    usb_func_t *f = &hs->f;
    static const char *const kname[HID_PORTS] = { "usb-kbd", "usb-kbd2", "usb-kbd3", "usb-kbd4",
                                                  "usb-kbd5", "usb-kbd6", "usb-kbd7", "usb-kbd8" };
    static const char *const mname[HID_PORTS] = { "usb-mouse", "usb-mouse2", "usb-mouse3", "usb-mouse4",
                                                  "usb-mouse5", "usb-mouse6", "usb-mouse7", "usb-mouse8" };
    f->name       = kind == HID_KEYBOARD ? kname[nth] : mname[nth];
    f->dev_desc   = kind == HID_KEYBOARD ? kbd_dev_desc[nth] : mouse_dev_desc[nth];
    f->cfg_desc   = kind == HID_KEYBOARD ? kbd_cfg_desc : mouse_cfg_desc;
    f->strings    = hid_strings;
    f->nstrings   = STR_COUNT;
    f->handle_control = hid_control;
    f->handle_data    = hid_data;
    f->on_reset       = hid_reset;
    usb_func_init(f, USB_SPEED_FULL);
    core_handle_packet = f->dev.handle_packet;
    core_reset         = f->dev.reset;
    f->dev.handle_packet = hid_handle_packet_locked;
    f->dev.reset         = hid_reset_locked;
}

/* ------------------------------------------------------------------ */
/* Host input                                                           */
/* ------------------------------------------------------------------ */

/* §quiesce — the router calls these from the input worker; the gate sits
 * OUTSIDE the device lock (i8042.c explains the deadlock it avoids). */
static void usb_kbd_drain(void)
{
    const UINT64 w0 = lat_on() ? tsc_rdtsc() : 0;
    guest_dev_enter();
    pthread_mutex_lock(&hid_mtx);
    if (w0) { const UINT64 w = tsc_to_us(tsc_rdtsc() - w0);
              if (w > 20000) serial_printf("[hid-lat] 드레인이 게이트 · 잠금을 %lu µs 기다림\n", w); }
    for (int p = 0; p < HID_PORTS; p++) {
        if (!g_hid_on[p] || g_hid[p].kind != HID_KEYBOARD) continue;
        hid_dev_t *hs = &g_hid[p];
        UINT8 sc;
        while (kbd_dev_get_scancode_sink((UINT8)(INPUT_SINK_USB1 + p), &sc)) {
            if (hs->n >= QUEUE_LENGTH) continue;          /* full: QEMU drops too */
            if (lat_on()) g_lat_q[p][(hs->head + hs->n) & QUEUE_MASK] = tsc_rdtsc();
            hs->keycodes[(hs->head + hs->n) & QUEUE_MASK] = sc;
            hs->n++;
        }
    }
    pthread_mutex_unlock(&hid_mtx);
    guest_dev_leave();
}

/* §hid-release — the guest is running again after the host UI held the machine
 * (ui.c exit_pause_to_running).  Whatever the guest saw pressed when the UI took
 * over — at the least the modifiers of the chord that opened it, whose releases
 * went to the UI — is released now, the USB form of the i8042 ledger's pay-back:
 * the keyboard drops its queued keys and reports «nothing held»; the mouse, if
 * its last report had a button down, reports the buttons up. */
static void usb_hid_release_held(void)
{
    guest_dev_enter();
    pthread_mutex_lock(&hid_mtx);
    for (int p = 0; p < HID_PORTS; p++) {
        if (!g_hid_on[p]) continue;
        hid_dev_t *hs = &g_hid[p];
        if (hs->kind == HID_KEYBOARD) {
            hs->head = hs->n = 0;
            if (hs->keys || (hs->modifiers & 0xFF)) hs->force_report = TRUE;
            hs->keys = 0;
            for (int i = 0; i < 16; i++) hs->key[i] = 0;
            hs->modifiers = 0;
        } else {
            hs->head += hs->n; hs->n = 0;               /* motion from before the UI: dropped */
            ptr_event_t *last = &hs->ptr[(hs->head - 1) & QUEUE_MASK];
            last->xdx = last->ydy = last->dz = 0;
            if (last->buttons) mouse_push(hs, 0, 0, 0, 0);
        }
    }
    pthread_mutex_unlock(&hid_mtx);
    guest_dev_leave();
}

static void usb_mouse_service(void)
{
    guest_dev_enter();
    pthread_mutex_lock(&hid_mtx);
    for (int p = 0; p < HID_PORTS; p++) {
        if (!g_hid_on[p] || g_hid[p].kind != HID_MOUSE) continue;
        INT16 dx, dy; INT8 dz; UINT8 b;
        if (mouse_dev_get_deltas_sink((UINT8)(INPUT_SINK_USB1 + p), &dx, &dy, &dz, &b))
            mouse_push(&g_hid[p], dx, dy, dz, b);
    }
    pthread_mutex_unlock(&hid_mtx);
    guest_dev_leave();
}

/* ------------------------------------------------------------------ */
/* Snapshot                                                             */
/* ------------------------------------------------------------------ */
/* §usb-snap (U6) — core state (EP0 machine included) + the HID state:
 * protocol, idle and the time left to the next idle report, LEDs, the held
 * keys and modifiers with the E0/E1 prefix state, and the event queue — the
 * reports the device holds but has not yet sent are device state like an
 * i8042 output buffer.  Time travels in µs (architectural), not as a host
 * TSC value.  A pre-U6 payload (HID_SNAP_BYTES_V1) had no queue, no idle
 * phase and only the low modifier byte. */
#define HID_TAIL         256
#define HID_SNAP_BYTES_V1 (USB_FUNC_SNAP_BYTES_V1 + 24)
#define HID_SNAP_BYTES   (USB_FUNC_SNAP_BYTES + HID_TAIL)

static void put32(UINT8 *p, UINT32 v) { p[0] = (UINT8)v; p[1] = (UINT8)(v >> 8); p[2] = (UINT8)(v >> 16); p[3] = (UINT8)(v >> 24); }
static UINT32 get32(const UINT8 *p) { return (UINT32)p[0] | (UINT32)p[1] << 8 | (UINT32)p[2] << 16 | (UINT32)p[3] << 24; }

static void hid_snap_save_dev(hid_dev_t *hs, UINT8 *o)
{
    pthread_mutex_lock(&hid_mtx);
    usb_func_snap_save(&hs->f, o);
    UINT8 *h = o + USB_FUNC_SNAP_BYTES;
    for (int i = 0; i < HID_TAIL; i++) h[i] = 0;
    h[0] = hs->protocol; h[1] = hs->idle; h[2] = hs->leds;
    h[3] = (UINT8)hs->modifiers; h[4] = hs->keys;
    for (int i = 0; i < 16; i++) h[5 + i] = hs->key[i];
    h[21] = (UINT8)(hs->modifiers >> 8);
    UINT64 now = guest_now();
    UINT64 left = (hs->idle && hs->idle_due > now && tsc_per_us) ? (hs->idle_due - now) / tsc_per_us : 0;
    put32(h + 22, (UINT32)left);
    h[26] = (UINT8)(hs->head & QUEUE_MASK);
    h[27] = (UINT8)hs->n;
    for (int i = 0; i < QUEUE_LENGTH; i++) h[28 + i] = hs->keycodes[i];
    for (int i = 0; i < QUEUE_LENGTH; i++) {
        UINT8 *e = h + 44 + i * 13;
        put32(e, (UINT32)hs->ptr[i].xdx); put32(e + 4, (UINT32)hs->ptr[i].ydy);
        put32(e + 8, (UINT32)hs->ptr[i].dz); e[12] = hs->ptr[i].buttons;
    }
    h[252] = hs->force_report ? 1 : 0;
    pthread_mutex_unlock(&hid_mtx);
}

static EFI_STATUS hid_snap_load_dev(hid_dev_t *hs, const UINT8 *in, UINT32 size)
{
    BOOLEAN v1 = size == HID_SNAP_BYTES_V1;
    if (!v1 && size != HID_SNAP_BYTES) return EFI_COMPROMISED_DATA;
    pthread_mutex_lock(&hid_mtx);
    usb_func_snap_load(&hs->f, in, v1);
    const UINT8 *h = in + (v1 ? USB_FUNC_SNAP_BYTES_V1 : USB_FUNC_SNAP_BYTES);
    hs->protocol = h[0]; hs->idle = h[1]; hs->leds = h[2];
    hs->modifiers = h[3]; hs->keys = h[4] > 16 ? 16 : h[4];
    for (int i = 0; i < 16; i++) hs->key[i] = h[5 + i];
    hs->head = hs->n = 0;
    idle_arm(hs);
    if (!v1) {
        hs->modifiers |= (UINT16)((h[21] & 0x03) << 8);
        if (hs->idle) hs->idle_due = guest_now() + (UINT64)get32(h + 22) * tsc_per_us;
        hs->head = h[26] & QUEUE_MASK;
        hs->n    = h[27] > QUEUE_LENGTH ? QUEUE_LENGTH : h[27];
        for (int i = 0; i < QUEUE_LENGTH; i++) hs->keycodes[i] = h[28 + i];
        for (int i = 0; i < QUEUE_LENGTH; i++) {
            const UINT8 *e = h + 44 + i * 13;
            hs->ptr[i].xdx = (INT32)get32(e); hs->ptr[i].ydy = (INT32)get32(e + 4);
            hs->ptr[i].dz  = (INT32)get32(e + 8); hs->ptr[i].buttons = e[12];
        }
        hs->force_report = h[252] != 0;
    }
    pthread_mutex_unlock(&hid_mtx);
    return EFI_SUCCESS;
}

static UINT32 hid_snap_size(void) { return HID_SNAP_BYTES; }
/* Module per instance, named by kind and order: the first keyboard (mouse) keeps
 * the U4–U6 module 'USBK' ('USBM'); a second one is 'USK2' ('USM2'), then 'USK3' · 'USK4'. */
#define HID_SNAP_FN(i) \
    static void hid##i##_save(void *b) { hid_snap_save_dev(&g_hid[i], (UINT8 *)b); } \
    static EFI_STATUS hid##i##_load(const void *b, UINT32 n) { return hid_snap_load_dev(&g_hid[i], (const UINT8 *)b, n); }
HID_SNAP_FN(0) HID_SNAP_FN(1) HID_SNAP_FN(2) HID_SNAP_FN(3) HID_SNAP_FN(4) HID_SNAP_FN(5) HID_SNAP_FN(6) HID_SNAP_FN(7)
static void (*const hid_save_fn[HID_PORTS])(void *) = { hid0_save, hid1_save, hid2_save, hid3_save,
                                                        hid4_save, hid5_save, hid6_save, hid7_save };
static EFI_STATUS (*const hid_load_fn[HID_PORTS])(const void *, UINT32) = { hid0_load, hid1_load, hid2_load, hid3_load,
                                                                            hid4_load, hid5_load, hid6_load, hid7_load };
static snapshot_device_ops_t hid_snap_ops[HID_PORTS];

/* ------------------------------------------------------------------ */
/* Public                                                               */
/* ------------------------------------------------------------------ */

/* The modules' names go by rank among the devices of a kind, in port order — what a fresh start with the same ports
 * gives them, so a snapshot taken after some plugging finds its devices there. */
static void hid_name_modules(void)
{
    static const char *const kmod[HID_PORTS] = { "usb_kbd", "usb_kbd2", "usb_kbd3", "usb_kbd4",
                                                 "usb_kbd5", "usb_kbd6", "usb_kbd7", "usb_kbd8" };
    static const char *const mmod[HID_PORTS] = { "usb_mouse", "usb_mouse2", "usb_mouse3", "usb_mouse4",
                                                 "usb_mouse5", "usb_mouse6", "usb_mouse7", "usb_mouse8" };
    int rank[2] = { 0, 0 };
    for (int p = 0; p < HID_PORTS; p++) {
        if (!g_hid_on[p]) continue;
        int mouse = g_hid[p].kind == HID_MOUSE, nth = rank[mouse]++;
        hid_snap_ops[p].name  = mouse ? mmod[nth] : kmod[nth];
        hid_snap_ops[p].magic = nth == 0 ? (mouse ? 0x4D425355U /* 'USBM' */ : 0x4B425355U /* 'USBK' */)
                              : (mouse ? 0x004D5355U /* 'USM' */ : 0x004B5355U /* 'USK' */) | (UINT32)('1' + nth) << 24;
    }
}

usb_device_t *usb_hid_device(int port, int mouse)
{
    if (port < 0 || port >= HID_PORTS) return NULL;
    if (!g_hid_on[port]) {
        int kind = mouse ? HID_MOUSE : HID_KEYBOARD;
        int nth = 0;                                /* the first serial number no other device of the kind has */
        for (int q = 0; q < HID_PORTS; q++)
            if (g_hid_on[q] && g_hid[q].kind == kind && g_hid[q].nth == nth) { nth++; q = -1; }
        { UINT8 sc; while (kbd_dev_get_scancode_sink((UINT8)(INPUT_SINK_USB1 + port), &sc)) { } }   /* from an earlier one */
        pthread_mutex_lock(&hid_mtx);
        hid_setup(&g_hid[port], kind, nth);
        g_hid_on[port] = TRUE;
        pthread_mutex_unlock(&hid_mtx);
        hid_name_modules();
        snapshot_device_ops_t *o = &hid_snap_ops[port];
        o->version = 1;
        o->size    = hid_snap_size;
        o->save    = hid_save_fn[port];
        o->load    = hid_load_fn[port];
        snapshot_register(o);
        input_router_set_guest_usb_input(usb_kbd_drain, usb_mouse_service);
        input_router_set_guest_release_held(usb_hid_release_held);
        serial_printf("[usb-hid] %a on root port %d — fed by the host %a routed there (USB Configuration)\n",
                      mouse ? "mouse" : "keyboard", (INT64)(port + 1), mouse ? "mouse" : "keyboard");
    }
    return &g_hid[port].f.dev;
}

/* §usb-live — unplugged. */
void usb_hid_remove(int port)
{
    if (port < 0 || port >= HID_PORTS || !g_hid_on[port]) return;
    pthread_mutex_lock(&hid_mtx);
    g_hid_on[port] = FALSE;
    pthread_mutex_unlock(&hid_mtx);
    snapshot_unregister(&hid_snap_ops[port]);
    hid_name_modules();
}
