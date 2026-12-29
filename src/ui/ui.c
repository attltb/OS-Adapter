/*
 * ui.c — Hypervisor UI top-level state + rendering entry.
 *
 * Tri-state model (UI_MODE_RUNNING / UI_MODE_ACTIVE / UI_MODE_PAUSED_NO_UI,
 * see ui.h).  ACTIVE is the only mode that shows the overlay and consumes
 * UI input; the other two are "guest running" and "guest paused, overlay
 * hidden" respectively.
 *
 * Menu interaction runs from ui_tick() on the host clock (~60 Hz) —
 * drains input_router's UI event queue, updates selection / activates
 * items, re-renders the menu when dirty.
 */

#include "tools/host_disk.h"
#include "ui/ui.h"
#include "ui/ui_boot.h"
#include "ui/ui_draw.h"
#include "ui/ui_toast.h"
#include "ui/ui_modal.h"
#include "ui/ui_overlay.h"
#include "ui/ui_picker.h"   /* §picker-overlay — the box's place */
#include "ui/ui_setup.h"
#include "ui/ui_manager.h"
#include "ui/ui_snapshot.h"
#include "ui/ui_hostlog.h"
#include "ui/ui_exec.h"
#include "ui/ui_memview.h"
#include "ui/ui_screenshot.h"
#include "ui/ui_usbdisks.h"
#include "ui/ui_mscreen.h"
#include "ui/ui_macroapp.h"
#include "ui/ui_console.h"
#include "render/render_ctx.h"
#include "render/surface.h"
#include "render/fb.h"
#include "tools/screenshot.h"
#include "tools/vidcap.h"
#include "tools/macro.h"          /* §11.14 recording input */
#include "driver/hotkey.h"
#include "render/guest_view.h"
#include "config/setup_cfg.h"
#include "tools/serial.h"
#include "tools/snapshot.h"
#include "tools/timer.h"          /* timer_wake_now — §pause-kick (재개 알림) */
#include "tools/tsc.h"
#include "fs/meta.h"
#include "driver/kbd_dev.h"
#include "driver/mouse_dev.h"
#include "driver/input_router.h"
#include "guest/kbd/i8042.h"
#include "guest/command.h"      /* bsp_is_vcpu_thread — §attention */
#include "vm.h"                 /* vcpu_request_loop_top / vcpu_is_parked / vcpu_rip */
#include "guest/cpu/x86/jit/jit_engine.h"   /* jit_gcount */
#include <unistd.h>             /* usleep */
#include <stdio.h>              /* snprintf */
#include <stdlib.h>             /* getenv */
#include "guest/usb/usb_auto.h"
#include "guest/glidept/glidept.h"
#include "guest/port/com_pass.h"
#include "guest/usb/usb_ports.h"
#include <string.h>

/* ================================================================== */
/* Cursor — Turbo Vision 식 cell-inverse                               */
/* ================================================================== */
/*
 * 게스트 OS (Win 3.x, DOS 앱…) 가 자체 화살표 커서를 그릴 수 있어
 * 같은 모양의 커서가 화면에 둘 떠 헷갈린다.  대신 커서가 위치한
 * 9×16 cell 의 색을 통째로 반전시켜 BIOS Setup / Turbo Vision
 * 미감과 일관된 시스템 전용 커서로 만든다.  어떤 게스트도 이 모양을
 * 쓰지 않으므로 시각적 충돌이 영구적으로 사라진다.
 */

/* ================================================================== */
/* Menu schema                                                         */
/* ================================================================== */

typedef enum {
    ITEM_ACTION_NONE,          /* divider */
    ITEM_ACTION_CONTINUE,      /* ACTIVE → prev_non_active */
    ITEM_ACTION_PAUSE_RESUME,  /* ACTIVE → (prev==RUNNING ? PAUSED_NO_UI : RUNNING) */
    ITEM_ACTION_SCREEN_CAPTURE,
    ITEM_ACTION_VIDEO_CAPTURE, /* §vidcap — start / stop (label follows the state) */
    ITEM_ACTION_SNAPSHOT,
    ITEM_ACTION_SETUP,
    /* Quick menus (ui_request_quick_menu) */
    ITEM_ACTION_QSET,          /* ui_setup_quick_set(qvar, qval) */
    ITEM_ACTION_QCYCLE,        /* qvar to its next value (qval = how many values) */
    ITEM_ACTION_QMEDIA_CHANGE, /* open the Picker for drive qval; Del or a click on [x] ejects (marked = there is a disc) */
    ITEM_ACTION_QMENU,         /* the quick menu qval, in the same place (Esc comes back) */
    ITEM_ACTION_QUSB,          /* host disk qval: to the guest / back */
} item_action_t;

typedef struct {
    const char    *label;      /* "C_ontinue" — '_' prefixes the hotkey glyph */
    item_action_t  action;
    BOOLEAN        divider;    /* TRUE → label ignored, draws a horizontal rule */
    /* Quick-menu rows only */
    BOOLEAN        heading;    /* group title — yellow, not selectable */
    BOOLEAN        marked;     /* current choice of a group — bullet in front */
    const char    *value;      /* right-aligned value text, or NULL */
    UINT8          qvar;       /* quick_var_t */
    INT8           qval;
    BOOLEAN        eject;      /* a drive with a disc in it: «[x]» at the right end */
    BOOLEAN        step;       /* §cpu-slow — one row for a long list: «◄ value ►», Left / Right pick, Enter applies (CPU Speed) */
} menu_item_t;
#define STEP_W 20              /* the «◄ … ►» field, cells */

/* Turbo Vision 관례: '_' 가 핫키 글자 **앞**에 와서 그 글자를 강조.
 * 예: "_Continue" → 'C' 강조 + 'C' 키가 핫키.
 *
 * Pause 자리는 두 라벨을 쓴다 — prev_non_active_mode 에 따라 ui_tick 이
 * 고른다. */
static const char *PAUSE_LABEL  = "_Pause";
static const char *RESUME_LABEL = "_Resume";

static const menu_item_t layer1_all[] = {
    { "_Continue",       ITEM_ACTION_CONTINUE,       FALSE },
    { "_Pause",          ITEM_ACTION_PAUSE_RESUME,   FALSE },
    { NULL,              ITEM_ACTION_NONE,           TRUE  },
    { "_Media & USB...", ITEM_ACTION_QMENU, FALSE, .qval = UI_QMENU_MEDIA },      /* «Media...» without USB (sync_labels) */
    { "_Display...",     ITEM_ACTION_QMENU, FALSE, .qval = UI_QMENU_DISPLAY },
    { "Per_formance...", ITEM_ACTION_QMENU, FALSE, .qval = UI_QMENU_PERF },
    { NULL,              ITEM_ACTION_NONE,           TRUE  },
    { "_Screen Capture", ITEM_ACTION_SCREEN_CAPTURE, FALSE },
    { "Start _Video Capture", ITEM_ACTION_VIDEO_CAPTURE, FALSE },
    /* Snapshot 은 'S' 를 Screen Capture 가 쓰므로 두 번째 글자 'n' 으로. */
    { "S_napshot...",    ITEM_ACTION_SNAPSHOT,       FALSE },
    { NULL,              ITEM_ACTION_NONE,           TRUE  },
    { "_OS Adapter Setup", ITEM_ACTION_SETUP,          FALSE },
};
#define LAYER1_N (sizeof layer1_all / sizeof layer1_all[0])
static menu_item_t layer1_items[LAYER1_N];

/* The menu the ACTIVE box shows: the Ctrl+Alt+Pause menu, or a quick menu
 * (ui_request_quick_menu) built into qmenu_items. */
#define QMENU_MAX 32
static menu_item_t  qmenu_items[QMENU_MAX];
static char         qmenu_text[QMENU_MAX][2][48];
static usb_auto_row_t qmenu_usb[USB_AUTO_ROWS];
static menu_item_t *menu_items = layer1_items;
static UINT8        menu_count;
/* A small guest picture is 320 lines or fewer = 20 cells: title, rules, padding and the shadow take 5, the rest scrolls
 * (2026-12-27 user: «vertical can be as low as 320 lines»). */
#define MENU_VIS 15
static UINT8        menu_top;
static BOOLEAN      qmenu_from_menu;       /* opened from the Ctrl+Alt+Pause menu: Esc goes back to it */
#define MENU_ROWS   (menu_count < MENU_VIS ? menu_count : MENU_VIS)
static const char  *menu_title = "OS Adapter";
static UINT32       g_menu_w   = 28;
static ui_qmenu_t   g_qmenu;               /* which one qmenu_items holds */

/* ================================================================== */
/* State                                                               */
/* ================================================================== */

static struct {
    ui_mode_t mode;
    /* ACTIVE 진입 직전의 non-ACTIVE 모드.  Continue 는 여기로 복귀,
     * Pause/Resume 는 여기의 반대쪽으로 전이. */
    ui_mode_t prev_non_active_mode;
    UINT8     selected_index;
    BOOLEAN   dirty;          /* 다음 ui_tick 에서 메뉴를 다시 그려야 함 */
} ui_state;

/* ---- 박스 레이아웃 ---------------------------------------------- */
#define BOX_CELL_W   g_menu_w
#define BOX_CELL_H   (1 /* 제목 */ + 1 /* 타이틀-항목 구분선 */ + \
                      (UINT32)MENU_ROWS + 2 /* 상·하 padding */)
#define BOX_CELL_X   ((UI_COLS - BOX_CELL_W) / 2)
#define BOX_CELL_Y   ((UI_ROWS - BOX_CELL_H) / 2)

/* ================================================================== */
/* Menu helpers                                                        */
/* ================================================================== */

/* §usb-auto — a machine with USB ports, on a computer whose USB disks are ours to give (not a desktop's). */
static BOOLEAN usb_ours(void) { return usb_ports_any() && !getenv("OSA_REMOTE"); }

static void show_layer1(void)
{
    menu_items = layer1_items; menu_count = LAYER1_N; menu_top = 0;
    menu_title = "OS Adapter"; g_menu_w = 28;
}

/* Pause 행 라벨을 현재 prev_non_active_mode 기준으로 동기화. */
static void sync_pause_label(void)
{
    for (UINT32 i = 0; i < LAYER1_N; i++) {
        menu_item_t *it = &layer1_items[i];
        if (it->action == ITEM_ACTION_PAUSE_RESUME)
            it->label = ui_state.prev_non_active_mode == UI_MODE_PAUSED_NO_UI ? RESUME_LABEL : PAUSE_LABEL;
        /* §vidcap — the same row starts and stops (DESIGN-VIDEO-CAPTURE §2) */
        if (it->action == ITEM_ACTION_VIDEO_CAPTURE)
            it->label = vidcap_active() ? "Stop _Video Capture" : "Start _Video Capture";
        if (it->action == ITEM_ACTION_QMENU && it->qval == UI_QMENU_MEDIA && !usb_ours()) it->label = "_Media...";
    }
}

/* Turbo Vision 관례의 '_X' 핫키 글자 추출 (소문자).  '_' 뒤가 letter 가
 * 아니면 0 반환 (Snapshot_... 같은 케이스 — 핫키 없음으로 취급). */
static char item_hotkey(const menu_item_t *it)
{
    if (!it->label || menu_items != layer1_items) return 0;      /* a disk's name may have a '_' in it */
    for (const char *p = it->label; *p; p++) {
        if (*p == '_' && *(p + 1)) {
            char c = *(p + 1);
            if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
            if (c >= 'a' && c <= 'z') return c;
            return 0;
        }
    }
    return 0;
}

static BOOLEAN index_is_selectable(UINT8 i)
{
    return i < menu_count && !menu_items[i].divider && !menu_items[i].heading;
}

static UINT8 first_selectable(void)
{
    for (UINT8 i = 0; i < menu_count; i++)
        if (index_is_selectable(i)) return i;
    return 0;  /* unreachable with current menu */
}

static UINT8 navigate(UINT8 from, INT8 dir)
{
    UINT8 i = from;
    for (UINT32 n = 0; n < menu_count; n++) {
        INT32 next = (INT32)i + dir;
        if (next < 0) next = (INT32)menu_count - 1;
        if (next >= (INT32)menu_count) next = 0;
        i = (UINT8)next;
        if (index_is_selectable(i)) return i;
    }
    return from;
}

/* ================================================================== */
/* Rendering                                                           */
/* ================================================================== */

static void draw_menu_label(UINT32 cx, UINT32 cy, const char *label,
                            UINT32 fg, UINT32 hotkey_color, UINT32 bg)
{
    BOOLEAN hotkey_taken = FALSE;
    UINT32 col = cx;
    for (const char *p = label; *p; p++) {
        if (*p == '_' && !hotkey_taken && menu_items == layer1_items) {
            if (*(p + 1)) {
                char buf[2] = { *(p + 1), 0 };
                ui_draw_string(&hypervisor_surface, col, cy, buf,
                               hotkey_color, bg);
                col += 1;
                p++;
                hotkey_taken = TRUE;
            }
        } else {
            char buf[2] = { *p, 0 };
            ui_draw_string(&hypervisor_surface, col, cy, buf, fg, bg);
            col += 1;
        }
    }
}

static void draw_layer1_menu(void)
{
    surface_t *s = &hypervisor_surface;
    if (!s->pixels) return;

    /* hyp.used 영역 (박스 + shadow 1 cell 띠) 을 먼저 transparent 로
     * 채운다.  박스 본체와 shadow 가 그 위에 opaque/UI_SHADOW 로 덮어
     * 쓰지만, 둘 다 차지하지 않는 모서리 cell (우상단·좌하단) 은
     * transparent 로 남아 compositor 가 게스트를 통과시킨다. */
    ui_fill_rect(s,
                 BOX_CELL_X * UI_CELL_W,
                 BOX_CELL_Y * UI_CELL_H,
                 (BOX_CELL_W + 1) * UI_CELL_W,
                 (BOX_CELL_H + 1) * UI_CELL_H,
                 UI_TRANSPARENT);

    /* 박스 (더블라인, 파란 배경, 흰 테두리, shadow).
     * inline_shadow=FALSE — hypervisor_surface 라 compositor 가 sentinel
     * 보고 게스트 위에 resolve 한다. */
    ui_draw_shadow_box(s,
                       BOX_CELL_X, BOX_CELL_Y,
                       BOX_CELL_W, BOX_CELL_H,
                       CGA_WHITE, CGA_BLUE,
                       FALSE /* inline_shadow */,
                       TRUE  /* doubleline */);

    /* 제목 */
    {
        const char *title = menu_title;
        UINT32 title_len = 0;
        for (const char *p = title; *p; p++) title_len++;
        UINT32 tx = BOX_CELL_X + (BOX_CELL_W - title_len) / 2;
        UINT32 ty = BOX_CELL_Y + 1;
        ui_draw_string(s, tx, ty, title, CGA_YELLOW, CGA_BLUE);
    }

    /* 타이틀-항목 구분선 */
    {
        UINT32 gy = BOX_CELL_Y + 2;
        UINT32 px_left  = (BOX_CELL_X) * UI_CELL_W;
        UINT32 px_right = (BOX_CELL_X + BOX_CELL_W - 1) * UI_CELL_W;
        ui_draw_char(s, px_left,  gy * UI_CELL_H, 0xCC, CGA_WHITE, CGA_BLUE);
        ui_draw_char(s, px_right, gy * UI_CELL_H, 0xB9, CGA_WHITE, CGA_BLUE);
        for (UINT32 i = 1; i < BOX_CELL_W - 1; i++) {
            UINT32 px = (BOX_CELL_X + i) * UI_CELL_W;
            ui_draw_char(s, px, gy * UI_CELL_H, 0xCD, CGA_WHITE, CGA_BLUE);
        }
    }

    /* 항목들 */
    UINT32 item_cy = BOX_CELL_Y + 3;

    if (ui_state.selected_index < menu_top + 1) menu_top = ui_state.selected_index ? ui_state.selected_index - 1 : 0;   /* its heading too */
    if (ui_state.selected_index >= menu_top + MENU_ROWS) menu_top = (UINT8)(ui_state.selected_index - MENU_ROWS + 1);
    for (UINT32 i = menu_top; i < (UINT32)menu_top + MENU_ROWS; i++) {
        const menu_item_t *it = &menu_items[i];
        UINT32 row = item_cy + i - menu_top;

        if (it->divider) {
            for (UINT32 c = 1; c < BOX_CELL_W - 1; c++) {
                UINT32 px = (BOX_CELL_X + c) * UI_CELL_W;
                ui_draw_char(s, px, row * UI_CELL_H, 0xC4,
                             CGA_LIGHT_GRAY, CGA_BLUE);
            }
            continue;
        }

        if (it->heading) {
            ui_draw_string(s, BOX_CELL_X + 2, row, it->label, CGA_YELLOW, CGA_BLUE);
            continue;
        }

        BOOLEAN selected = (i == ui_state.selected_index);

        /* Selected row: 박스 내부 폭 전체에 cyan 배경으로 칠한다 ("bar"
         * 스타일).  Unselected row 는 파란 배경 + 흰 글자. */
        UINT32 fg          = selected ? CGA_BLACK : CGA_WHITE;
        UINT32 bg          = selected ? CGA_LIGHT_CYAN : CGA_BLUE;
        UINT32 hotkey_fg   = CGA_YELLOW;

        /* bar 를 먼저 칠한다.  좌우 테두리(╟ ╢) 직전까지 = 박스 내부. */
        ui_fill_rect(s,
                     (BOX_CELL_X + 1) * UI_CELL_W,
                     row * UI_CELL_H,
                     (BOX_CELL_W - 2) * UI_CELL_W,
                     UI_CELL_H,
                     bg);

        UINT32 item_cx = BOX_CELL_X + 2;   /* 좌 padding 2 cell */
        if (menu_items != layer1_items) {
            /* Quick menu: bullet column, label, value flush right. */
            if (it->marked)
                ui_draw_char(s, (item_cx + 1) * UI_CELL_W, row * UI_CELL_H, 0x07, fg, bg);
            item_cx += 3;
            if (it->value && !it->step) {
                UINT32 vl = 0;
                for (const char *p = it->value; *p; p++) vl++;
                if (it->eject) {
                    ui_draw_string(s, BOX_CELL_X + BOX_CELL_W - 5, row, "[x]", selected ? CGA_BLACK : CGA_YELLOW, bg);
                    vl += 4;
                }
                ui_draw_string(s, BOX_CELL_X + BOX_CELL_W - 2 - vl, row, it->value,
                               selected ? CGA_BLACK : CGA_LIGHT_CYAN, bg);
            }
        }
        if (it->step) {
            UINT32 len = 0;
            for (const char *p = it->value; *p; p++) len++;
            if (it->qval != (INT8)cpu_speed_ladder[CPU_SPEED_LADDER_N - 1])
                ui_draw_char(s, item_cx * UI_CELL_W, row * UI_CELL_H, 0x11, fg, bg);
            if (it->qval != (INT8)cpu_speed_ladder[0])
                ui_draw_char(s, (item_cx + STEP_W - 1) * UI_CELL_W, row * UI_CELL_H, 0x10, fg, bg);
            ui_draw_string(s, item_cx + (STEP_W - len) / 2, row, it->value, fg, bg);
            continue;
        }
        draw_menu_label(item_cx, row, it->label, fg, hotkey_fg, bg);
    }

    /* more above / below */
    if (menu_top)
        ui_draw_char(s, (BOX_CELL_X + BOX_CELL_W - 2) * UI_CELL_W, item_cy * UI_CELL_H, 0x1E, CGA_YELLOW, CGA_BLUE);
    if (menu_top + MENU_ROWS < menu_count)
        ui_draw_char(s, (BOX_CELL_X + BOX_CELL_W - 2) * UI_CELL_W, (item_cy + MENU_ROWS - 1) * UI_CELL_H, 0x1F, CGA_YELLOW, CGA_BLUE);

    /* used_rect = 박스 + 오른쪽·아래 1 cell shadow */
    UINT32 ux = BOX_CELL_X * UI_CELL_W;
    UINT32 uy = BOX_CELL_Y * UI_CELL_H;
    UINT32 uw = (BOX_CELL_W + 1) * UI_CELL_W;
    UINT32 uh = (BOX_CELL_H + 1) * UI_CELL_H;

    s->used.x = ux;
    s->used.y = uy;
    s->used.w = uw;
    s->used.h = uh;
    s->dirty = s->used;
}

/* ACTIVE 탈출 시 hypervisor_surface 에 쓴 메뉴 잔상을 지우기 위한
 * 빈 used_rect 설정.  compositor 는 used=0 이면 오버레이 복사를 skip
 * 하므로 결과는 LAYER_GUEST_ONLY 와 동일. */
static void clear_overlay_used(void)
{
    hypervisor_surface.used.x = 0;
    hypervisor_surface.used.y = 0;
    hypervisor_surface.used.w = 0;
    hypervisor_surface.used.h = 0;
}

/* PAUSED_NO_UI 전용 우상단 인디케이터.  guest 가 진짜 frozen 된 것과
 * 구분시키기 위한 한 셀 라인 — "[PAUSED]".  POST 시절 경고 컬러 관례
 * (red bg + yellow fg).  used_rect 은 정확히 이 8 cell × 1 row 만 잡아
 * 게스트 화면 가림을 최소화. */
#define PAUSED_TEXT       "[PAUSED]"
#define PAUSED_TEXT_LEN   8

/* [PAUSED] 인디케이터는 post-compositor overlay 로 그려진다 — hypervisor
 * _surface 의 used_rect 를 먹지 않으므로 ACTIVE (메뉴 떠 있을 때) 와
 * PAUSED_NO_UI 양쪽에서 동시에 보일 수 있다.  render 는 present_frame
 * 에서 ui_paused_indicator_draw_onto 로 호출. */

/* ================================================================== */
/* RUNNING ↔ ACTIVE kbd/mouse reconciliation                           */
/* ================================================================== */
/*
 * Enter 는 RUNNING → ACTIVE 에만, exit 은 ACTIVE → RUNNING 에만 호출.
 * ACTIVE ↔ PAUSED_NO_UI 전이는 kbd/mouse 를 건드리지 않는다 — 그 구간
 * 동안 guest 는 계속 정지 상태이므로 reconcile 할 대상이 없음.
 */

/* ★Release-on-return, not release-on-enter.
 *
 * The old shape injected the held keys' BREAKs at ENTER and re-injected their
 * MAKEs at EXIT if still held.  Both halves were wrong in the same way: the
 * guest is STOPPED for the whole UI session, so it cannot consume the enter-time
 * batch — those bytes just sat in the KBC queue, and the only reason the scheme
 * appeared to work at all is that the i8042 queue happens to be snapshotted.
 * A snapshot taken from inside the UI therefore froze a machine whose guest RAM
 * said "held" while its device queue said "releasing", and every later attempt
 * to repair that from the guest side (BDA 0040:0017) was guessing at
 * hypervisor-owned knowledge.
 *
 * Now: remember the held set when we take the machine, and pay it back the
 * instant the guest runs again — unconditionally, including keys the user is
 * still physically holding (their eventual real key-up emits a harmless second
 * break).  kbd_dev carries the set, and snapshots it, so a UI-taken snapshot
 * resumes owing exactly the same releases. */
static void enter_pause_from_running(void)
{
    /* Nothing to record here any more.  What the guest believes is held is kept
     * continuously by the ledger (kbd_dev, fed by the guest's own reads), so this
     * transition has no moment it must not miss. */
    /* Drop bytes in flight on both sides of the boundary.  The kbd flush also
     * parks typematic, so a key held at the transition cannot resume repeating
     * into the guest from stale state. */
    i8042_flush_kbd_outq();
    kbd_dev_clear_scancode_queue();
    i8042_flush_aux_outq();
    mouse_dev_clear();
    tsc_pause_begin();
}

/* §attention — «the guest is paused» must be true of the vCPU, not just of
 * ui_state.mode.  enter_pause_from_running() only froze device time and the
 * callers flip the mode; the vCPU learns of it at its next boundary, and once
 * device time is frozen nothing rings that boundary for it.  So after the mode
 * is set, ring the run loop and wait for its ack (the pause gate) — bounded,
 * and loud when it does not come: that is exactly the state in which a
 * snapshot taken «while paused» is torn.  Called on the input/presenter
 * thread; the vCPU thread never calls it (it would wait on itself). */
static void settle_guest_pause(void)
{
    if (bsp_is_vcpu_thread() || !vcpu) return;
    UINT64 g0 = jit_gcount();
    vcpu_request_loop_top();
    for (UINT32 ms = 0; ms < 500; ms++) {
        if (vcpu_is_parked()) return;
        if ((ms % 100) == 99) vcpu_request_loop_top();       /* re-ring, in case the first landed mid-exit */
        usleep(1000);
    }
    /* Where is it?  gcount moving = executing guest code past the doorbell;
     * frozen + doorbell still set = blocked in a host call, not at a boundary. */
    extern volatile int g_jit_exit;
    serial_printf("[ui] pause: vCPU NOT parked after 500 ms (rip=%lx, gcount +%lu, doorbell=%d) — the guest may still be executing under the overlay\n",
                  vcpu_rip(vcpu), (UINT64)(jit_gcount() - g0), (INT64)g_jit_exit);
}

static void exit_pause_to_running(void)
{
    tsc_pause_end();
    /* §pause-kick — 게스트 시간이 다시 흐르기 시작했다는 것을 휠에 «알린다».
     * ★반드시 tsc_pause_end() 뒤 — 그 전에 부르면 휠이 아직 정지로 보고 GUEST
     * 엔트리를 또 건너뛴다.  이게 없으면 재개 후 첫 게스트 타이머가 휠의
     * POLL_INTERVAL(100 ms) 캡이 만료될 때까지 늦는다 (tools/timer.h §pause-kick). */
    timer_wake_now();
    /* Queue only — the pacer clocks these out one per handler frame, honouring
     * the 0xAD window and PS/2 wire time (see i8042_pump_one).  Hand-stuffing a
     * batch and expecting it to arrive intact is exactly what broke before. */
    kbd_dev_emit_guest_held_breaks(i8042_inject_kbd_byte);
    i8042_raise_kbd_irq_now();
    /* §hid-release — the same pay-back to a USB keyboard / mouse, whose held
     * set is the device's own report state (the i8042 ledger never saw it). */
    input_router_guest_release_held();
    kbd_dev_clear_scancode_queue();
    mouse_dev_clear();
}

/* Swallow the key that dismissed a UI overlay (Esc, or Enter on a menu action)
 * so it does not linger in the held bitmap — a key the guest never saw pressed
 * has no business being remembered as one.  (It used to matter far more: the
 * exit path re-injected MAKEs for everything still held, so a lingering Esc
 * landed a stray keystroke in the guest.  That re-make is gone — the exit path
 * now only pays back the set captured at ENTER — but keeping the bitmap honest
 * still keeps later captures and hotkey detection honest.)
 * Mirrors Layer-1's swallow_activation_key (which handles the ACTIVE-menu
 * exit precisely, incl. letter hotkeys) and the modal-dismiss force_release; a
 * no-op for keys not actually held — e.g. a hotkey-chord exit, whose chord
 * input_router already force-released.  Called by every overlay's direct→RUNNING
 * exit (Setup/Snapshot/Hostlog/Exec/Memview/Screenshot/Console). */
static void swallow_overlay_dismiss_keys(void)
{
    kbd_dev_force_release(0x01);   /* Esc  */
    kbd_dev_force_release(0x1C);   /* Enter */
}

/* ================================================================== */
/* Mode transitions                                                    */
/* ================================================================== */

/* ================================================================== */
/* Cursor focus — modal/menu 위에 cursor 가 올바르게 가두어지게         */
/* ================================================================== */
/*
 * cursor 좌표는 "현재 focus 의 local 좌표".  bounds 는 input_router 에
 * 직접 set, 시각화 origin 은 ui_draw_cursor_onto 에서 focus 별로 계산.
 *
 * Modal 이 떠 있으면 focus 가 modal 박스 안으로 옮겨지고, dismiss 시
 * 메뉴로 복귀 + 이전 위치 복원.  메뉴-local 과 modal-local 좌표는 의미가
 * 다르므로 전환 시 일관성을 위해 cursor 를 박스 중앙 (혹은 저장된 위치)
 * 으로 snap.
 */
typedef enum {
    CURSOR_FOCUS_MENU,      /* ACTIVE 의 Layer 1 메뉴 */
    CURSOR_FOCUS_SETUP,     /* SETUP 모드의 풀스크린 (탭+본문+팝업 모두) */
    CURSOR_FOCUS_SNAPSHOT,  /* SNAPSHOT 모드의 풀스크린 (리스트+디테일+메뉴바) */
    CURSOR_FOCUS_SCREENSHOT,/* SCREENSHOT (갤러리) 풀스크린 */
    CURSOR_FOCUS_USBDISKS,  /* USB Device Defaults 풀스크린 */
    CURSOR_FOCUS_HOSTLOG,   /* Layer 3 — Host Log 풀스크린 */
    CURSOR_FOCUS_EXEC,      /* Layer 3 — Execution State 풀스크린 */
    CURSOR_FOCUS_MEMVIEW,   /* Layer 3 — Memory Viewer 풀스크린 */
    CURSOR_FOCUS_MSCREEN,   /* screen condition editor — the picture's own pixels (ui_mscreen.c) */
    CURSOR_FOCUS_MACROAPP,  /* Layer 3 — Input & Output Macro */
    CURSOR_FOCUS_MODAL,
} cursor_focus_t;

static cursor_focus_t cursor_focus     = CURSOR_FOCUS_MENU;

/* Modal 진입 직전 focus 와 좌표를 저장해 dismiss 시 그 시점으로 복원.
 * type 으로 어디로 돌아갈지 분기 — ACTIVE 모달이면 MENU, SETUP 모달이면
 * SETUP. */
static cursor_focus_t saved_focus_type;
static INT32          saved_focus_cx;
static INT32          saved_focus_cy;
static BOOLEAN        saved_focus_valid;

static void cursor_focus_to_menu(void)
{
    /* shadow (오른쪽·아래 1 cell) 영역은 검정 바탕이라 invert 가 어색 —
     * 박스 본체만 cursor 영역. */
    UINT32 menu_w = BOX_CELL_W * UI_CELL_W;
    UINT32 menu_h = BOX_CELL_H * UI_CELL_H;
    input_router_set_cursor_bounds(menu_w, menu_h);
    if (saved_focus_valid && saved_focus_type == CURSOR_FOCUS_MENU) {
        /* 자식 모달 dismiss 시 부모 메뉴로 복귀 — 사용자가 직전에 있던
         * 위치 보존. */
        input_router_set_cursor(saved_focus_cx, saved_focus_cy);
        saved_focus_valid = FALSE;
    } else {
        /* 신규 진입 — 좌상단 모서리.  센터 시작은 사용자가 "메뉴가 닫히지
         * 않은 상태에서 외곽 빈 영역" 으로 마우스를 옮기려 할 때 거리감
         * 이 멀어 미관·UX 적으로 어색.  Aptio 도 모서리 시작. */
        input_router_set_cursor(0, 0);
    }
    cursor_focus = CURSOR_FOCUS_MENU;
}

/* 전체화면 앱 6 종 (Setup / Snapshot / Screenshot / Hostlog / Exec /
 * Memview) 는 모두 720×400 한 좌표계.  서로 사이 전환에선 cursor 좌표
 * 가 그대로 보존되어야 사용자가 같은 위치에서 작업 이어갈 수 있다.
 * 다른 모드 (ACTIVE/RUNNING/PAUSED) 에서 들어왔으면 이전 좌표는 다른
 * 좌표계라 의미 없음 — bounds 밖이면 (0,0) 으로 리셋. */
static void cursor_set_preserve_or_reset(UINT32 w, UINT32 h)
{
    INT32 cx, cy;
    input_router_get_cursor(&cx, &cy);
    if (cx >= 0 && cy >= 0 && cx < (INT32)w && cy < (INT32)h)
        input_router_set_cursor(cx, cy);
    else
        input_router_set_cursor(0, 0);
}

static void cursor_focus_to_setup(void)
{
    /* SETUP 좌표계 = composite = hypervisor 풀스크린 (720×400).  탭바 +
     * 본문 + 팝업 + 우측 help 패널 모두 한 좌표계 안.  Modal 만 별개
     * focus (modal 박스 local). */
    UINT32 setup_w = 720;   /* SCREEN_COLS * UI_CELL_W (9 px cell) */
    UINT32 setup_h = 400;   /* SCREEN_ROWS * UI_CELL_H (16 px cell) */
    input_router_set_cursor_bounds(setup_w, setup_h);
    if (saved_focus_valid && saved_focus_type == CURSOR_FOCUS_SETUP) {
        /* 모달 dismiss → Setup 본문으로 복귀.  직전 위치 보존. */
        input_router_set_cursor(saved_focus_cx, saved_focus_cy);
        saved_focus_valid = FALSE;
    } else {
        cursor_set_preserve_or_reset(setup_w, setup_h);
    }
    cursor_focus = CURSOR_FOCUS_SETUP;
}

static void cursor_focus_to_snapshot(void)
{
    /* SNAPSHOT 좌표계 = composite = hypervisor 풀스크린 (720×400).  Setup
     * 과 동일 사이즈 — 리스트/디테일/메뉴바/핫키 스트립 모두 한 좌표계 안. */
    UINT32 ss_w = 720;
    UINT32 ss_h = 400;
    input_router_set_cursor_bounds(ss_w, ss_h);
    if (saved_focus_valid && saved_focus_type == CURSOR_FOCUS_SNAPSHOT) {
        /* 모달 dismiss → Snapshot 본문으로 복귀.  직전 위치 보존. */
        input_router_set_cursor(saved_focus_cx, saved_focus_cy);
        saved_focus_valid = FALSE;
    } else {
        cursor_set_preserve_or_reset(ss_w, ss_h);
    }
    cursor_focus = CURSOR_FOCUS_SNAPSHOT;
}

static void cursor_focus_to_screenshot(void)
{
    /* Snapshot 과 동일한 좌표계 — composite 풀스크린 720×400. */
    input_router_set_cursor_bounds(720, 400);
    if (saved_focus_valid && saved_focus_type == CURSOR_FOCUS_SCREENSHOT) {
        input_router_set_cursor(saved_focus_cx, saved_focus_cy);
        saved_focus_valid = FALSE;
    } else {
        cursor_set_preserve_or_reset(720, 400);
    }
    cursor_focus = CURSOR_FOCUS_SCREENSHOT;
}

/* The screen condition editor: the cursor is a pixel of the picked picture (its size, not 720×400). */
static void cursor_focus_to_mscreen(void)
{
    UINT32 w = 0, h = 0;
    ui_mscreen_size(&w, &h);
    input_router_set_cursor_bounds(w, h);
    if (saved_focus_valid && saved_focus_type == CURSOR_FOCUS_MSCREEN) {
        input_router_set_cursor(saved_focus_cx, saved_focus_cy);
        saved_focus_valid = FALSE;
    }
    cursor_focus = CURSOR_FOCUS_MSCREEN;
}

static void cursor_focus_to_usbdisks(void)
{
    /* Snapshot 과 동일한 좌표계 — composite 풀스크린 720×400. */
    input_router_set_cursor_bounds(720, 400);
    if (saved_focus_valid && saved_focus_type == CURSOR_FOCUS_USBDISKS) {
        input_router_set_cursor(saved_focus_cx, saved_focus_cy);
        saved_focus_valid = FALSE;
    } else {
        cursor_set_preserve_or_reset(720, 400);
    }
    cursor_focus = CURSOR_FOCUS_USBDISKS;
}

/* Layer 3 inspection 앱들 — Snapshot/Screenshot 과 같은 좌표계 (720×400).
 * 함수가 거의 동일하지만 saved_focus_type 분기 위해 분리. */
static void cursor_focus_to_hostlog(void)
{
    input_router_set_cursor_bounds(720, 400);
    if (saved_focus_valid && saved_focus_type == CURSOR_FOCUS_HOSTLOG) {
        input_router_set_cursor(saved_focus_cx, saved_focus_cy);
        saved_focus_valid = FALSE;
    } else {
        cursor_set_preserve_or_reset(720, 400);
    }
    cursor_focus = CURSOR_FOCUS_HOSTLOG;
}

static void cursor_focus_to_macroapp(void)
{
    input_router_set_cursor_bounds(720, 400);
    if (saved_focus_valid && saved_focus_type == CURSOR_FOCUS_MACROAPP) {
        input_router_set_cursor(saved_focus_cx, saved_focus_cy);
        saved_focus_valid = FALSE;
    } else {
        cursor_set_preserve_or_reset(720, 400);
    }
    cursor_focus = CURSOR_FOCUS_MACROAPP;
}

static void cursor_focus_to_exec(void)
{
    input_router_set_cursor_bounds(720, 400);
    if (saved_focus_valid && saved_focus_type == CURSOR_FOCUS_EXEC) {
        input_router_set_cursor(saved_focus_cx, saved_focus_cy);
        saved_focus_valid = FALSE;
    } else {
        cursor_set_preserve_or_reset(720, 400);
    }
    cursor_focus = CURSOR_FOCUS_EXEC;
}

static void cursor_focus_to_memview(void)
{
    input_router_set_cursor_bounds(720, 400);
    if (saved_focus_valid && saved_focus_type == CURSOR_FOCUS_MEMVIEW) {
        input_router_set_cursor(saved_focus_cx, saved_focus_cy);
        saved_focus_valid = FALSE;
    } else {
        cursor_set_preserve_or_reset(720, 400);
    }
    cursor_focus = CURSOR_FOCUS_MEMVIEW;
}

static void cursor_focus_to_modal(void)
{
    /* Modal 진입 직전 focus 와 좌표 저장 → dismiss 시 복원.  ACTIVE 의
     * 메뉴 모달이면 MENU 로, SETUP 의 confirm 모달이면 SETUP 으로.   */
    INT32 cx, cy;
    input_router_get_cursor(&cx, &cy);
    saved_focus_type  = cursor_focus;
    saved_focus_cx    = cx;
    saved_focus_cy    = cy;
    saved_focus_valid = TRUE;

    UINT32 mw_cells, mh_cells;
    ui_modal_box_cell_size(&mw_cells, &mh_cells);
    UINT32 modal_w = mw_cells * UI_CELL_W;
    UINT32 modal_h = mh_cells * UI_CELL_H;
    input_router_set_cursor_bounds(modal_w, modal_h);
    /* 모달은 항상 신규 진입 (자기 자신을 자식으로 갖지 않음) — 좌상단
     * 시작 정책 적용. */
    input_router_set_cursor(0, 0);
    cursor_focus = CURSOR_FOCUS_MODAL;
}

/* Modal dismiss 시 호출 — saved_focus_type 에 따라 분기. */
static void cursor_focus_restore_from_modal(void)
{
    if (saved_focus_valid && saved_focus_type == CURSOR_FOCUS_SETUP) {
        cursor_focus_to_setup();
    } else if (saved_focus_valid && saved_focus_type == CURSOR_FOCUS_SNAPSHOT) {
        cursor_focus_to_snapshot();
    } else if (saved_focus_valid && saved_focus_type == CURSOR_FOCUS_SCREENSHOT) {
        cursor_focus_to_screenshot();
    } else if (saved_focus_valid && saved_focus_type == CURSOR_FOCUS_USBDISKS) {
        cursor_focus_to_usbdisks();
    } else if (saved_focus_valid && saved_focus_type == CURSOR_FOCUS_MSCREEN) {
        cursor_focus_to_mscreen();
    } else if (saved_focus_valid && saved_focus_type == CURSOR_FOCUS_HOSTLOG) {
        cursor_focus_to_hostlog();
    } else if (saved_focus_valid && saved_focus_type == CURSOR_FOCUS_EXEC) {
        cursor_focus_to_exec();
    } else if (saved_focus_valid && saved_focus_type == CURSOR_FOCUS_MACROAPP) {
        cursor_focus_to_macroapp();
    } else if (saved_focus_valid && saved_focus_type == CURSOR_FOCUS_MEMVIEW) {
        cursor_focus_to_memview();
    } else {
        cursor_focus_to_menu();
    }
}

/* enter_active 진입 시 1회 — cursor focus 를 메뉴로 초기화. */
static void cursor_lazy_init(void)
{
    static BOOLEAN cursor_ready = FALSE;
    if (cursor_ready) return;
    saved_focus_valid = FALSE;
    cursor_focus_to_menu();
    cursor_ready = TRUE;
}

/* Opened by a hotkey straight from the guest — Esc goes back to the guest, not
 * to the menu / Setup (DESIGN-SETUP-LAYOUT.md §3.7). */
static BOOLEAN setup_from_direct;
static BOOLEAN hostlog_from_direct, exec_from_direct, memview_from_direct;

static void enter_active(void)
{
    ui_state.prev_non_active_mode = ui_state.mode;
    BOOLEAN from_running = (ui_state.mode == UI_MODE_RUNNING);
    if (from_running)
        enter_pause_from_running();
    /* PAUSED_NO_UI → ACTIVE: tsc 이미 정지, kbd/mouse 건드리지 않음. */

    ui_state.mode = UI_MODE_ACTIVE;
    if (from_running) settle_guest_pause();
    qmenu_from_menu = FALSE;
    memcpy(layer1_items, layer1_all, sizeof layer1_items);
    show_layer1();
    ui_state.selected_index = first_selectable();
    sync_pause_label();
    /* 매 ACTIVE 진입마다 cursor focus 를 MENU 로 리셋 — 직전 SETUP 세션
     * 이 cursor_focus 를 SETUP 에 두고 떠났을 수 있어서 (leave_setup_direct
     * 가 RUNNING 으로 갈 때 cursor focus 를 안 건드림 — RUNNING 이 cursor
     * 안 쓰므로 무관하지만, 다음 ACTIVE 재진입 시 stale bounds 가 됨).
     * cursor_lazy_init 은 첫 진입의 one-shot init 으로 격하 (saved_focus_*
     * 초기화 + center 위치).  이후 진입은 cursor_focus_to_menu 가 자체로
     * bounds + 위치를 정리. */
    cursor_lazy_init();
    cursor_focus_to_menu();
    ui_state.dirty = TRUE;
    fb_clear(0x000000);

    serial_printf("[ui] ACTIVE (from %s)\n",
                  ui_state.prev_non_active_mode == UI_MODE_RUNNING
                      ? "RUNNING" : "PAUSED_NO_UI");
}

/* ACTIVE 탈출 — target 은 RUNNING 또는 PAUSED_NO_UI. */
static void leave_active(ui_mode_t target)
{
    if (target == UI_MODE_RUNNING)
        exit_pause_to_running();
    /* → PAUSED_NO_UI: tsc 유지, kbd/mouse 건드리지 않음. */

    ui_state.mode = target;

    /* PAUSED_NO_UI / RUNNING 모두 hypervisor overlay 는 필요 없음 —
     * [PAUSED] 는 post-compositor 오버레이로 따로 그려진다. */
    clear_overlay_used();

    /* guest_surface 가 dirty=0 이면 presenter 가 short-circuit 하므로
     * ACTIVE 구간 동안 바뀌지 않은 게스트 프레임이 다시 fb 에 올라오도록
     * 전체를 dirty 로 표시. */
    if (guest_surface.pixels)
        surface_dirty_mark(&guest_surface, 0, guest_surface.h);
    fb_clear(0x000000);

    serial_printf("[ui] leave ACTIVE → %s\n",
                  target == UI_MODE_RUNNING ? "RUNNING" : "PAUSED_NO_UI");
}

/* ================================================================== */
/* Item activation                                                     */
/* ================================================================== */

static void activate_continue(void)
{
    /* ACTIVE → prev_non_active_mode (revert whatever we came from). */
    leave_active(ui_state.prev_non_active_mode);
}

/* ACTIVE → SETUP (Layer 2).  hypervisor_surface 는 Layer 2 가 풀스크린
 * 으로 재사용한다.  메뉴 박스용 used_rect 을 Setup 이 덮어써도 되고,
 * Esc 로 ACTIVE 복귀 시 draw_layer1_menu 가 다시 own used_rect 을 설정
 * 하므로 여기선 별도 청소 불필요. */
static void enter_setup(void)
{
    setup_from_direct = FALSE;
    ui_state.mode = UI_MODE_SETUP;
    ui_setup_enter();
    cursor_focus_to_setup();
    fb_clear(0x000000);
    serial_print("[ui] SETUP (from ACTIVE)\n");
}

/* SETUP 을 탈출하는 두 경로:
 *   - Esc : ACTIVE 로 복귀 (Layer 1 메뉴 재등장).
 *   - 핫키 : prev_non_active_mode 로 즉시 (Layer 1 건너뜀).
 */
static void leave_setup_to_active(void)
{
    ui_setup_leave();
    ui_state.mode           = UI_MODE_ACTIVE;
    ui_setup_media_overlay(FALSE);
    ui_state.selected_index = first_selectable();
    sync_pause_label();
    cursor_focus_to_menu();
    ui_state.dirty = TRUE;   /* draw_layer1_menu 가 다음 tick 에 */
    fb_clear(0x000000);
    serial_print("[ui] leave SETUP → ACTIVE\n");
}

static void leave_setup_direct(void)
{
    ui_setup_leave();
    ui_mode_t target = ui_state.prev_non_active_mode;
    /* Pre-VM 경로는 entry 가 tsc_pause_begin 을 부르지 않았으므로
     * tsc_pause_end 를 호출하면 pause_offset 에 거대한 음수가 누적되어
     * tsc_now() 가 0 부근으로 점프 → 이미 등록된 guest-clock 타이머 들
     * (vga_render 포함) 의 next_tsc 가 미래에 멀리 있어 ~수 초 동안
     * 발화 안 함, 화면이 검정인 채 멈춘다.  guest 가 시작도 안 했으므로
     * held-key make 주입도 의미가 없다 (i8042 가 받아 가도 SeaBIOS 가
     * 아직 IRQ 를 안 풀어 큐 잔재만 남는다). */
    if (target == UI_MODE_RUNNING && !ui_setup_is_pre_vm()) {
        swallow_overlay_dismiss_keys();
        exit_pause_to_running();
    }
    ui_state.mode = target;
    ui_setup_media_overlay(FALSE);
    clear_overlay_used();
    if (guest_surface.pixels)
        surface_dirty_mark(&guest_surface, 0, guest_surface.h);
    fb_clear(0x000000);
    serial_printf("[ui] leave SETUP → %s (direct)\n",
                  target == UI_MODE_RUNNING ? "RUNNING" : "PAUSED_NO_UI");
}

/* Snapshot/Screenshot 진입 경로 추적 — Esc 가 부모 모드로 한 단계 pop
 * 하도록.  네 가지 경로:
 *   - ACTIVE → SNAPSHOT (Layer 1 메뉴 활성화): from_setup=F, from_direct=F
 *   - SETUP  → SNAPSHOT (Setup Tools 항목):   from_setup=T, from_direct=F
 *   - RUNNING/PAUSED_NO_UI → SNAPSHOT (hotkey 직행):
 *                                              from_setup=F, from_direct=T
 *   (마지막 = leave_*_direct 가 Esc 종료에도 사용됨 — 부모 layer 없음)
 * Screenshot 도 같은 구조. */
static BOOLEAN snapshot_from_setup;
static BOOLEAN snapshot_from_direct;
static BOOLEAN screenshot_from_setup;
static BOOLEAN screenshot_from_direct;

/* ACTIVE → SNAPSHOT (Layer 2 동급).  Setup 과 동일하게 hypervisor_surface
 * 를 풀스크린으로 점유.  TSC 는 ACTIVE 진입 시 이미 동결 상태. */
static void enter_snapshot(void)
{
    ui_state.mode = UI_MODE_SNAPSHOT;
    snapshot_from_setup  = FALSE;
    snapshot_from_direct = FALSE;
    ui_snapshot_enter();
    cursor_focus_to_snapshot();
    fb_clear(0x000000);
    serial_print("[ui] SNAPSHOT (from ACTIVE)\n");
}

/* SETUP → SNAPSHOT (Layer 3 app 패턴 — Setup 상태 보존, mode 만 전이). */
static void enter_snapshot_from_setup(void)
{
    ui_state.mode = UI_MODE_SNAPSHOT;
    snapshot_from_setup  = TRUE;
    snapshot_from_direct = FALSE;
    ui_snapshot_enter();
    cursor_focus_to_snapshot();
    fb_clear(0x000000);
    serial_print("[ui] SNAPSHOT (from SETUP)\n");
}

/* RUNNING / PAUSED_NO_UI → SNAPSHOT (hotkey 직행 — Layer 1 건너뜀).  ACTIVE
 * 경유 안 하므로 enter_active 가 하던 pause + kbd settle 도 여기서 직접.
 * Esc/hotkey 종료는 leave_snapshot_direct 가 prev_non_active_mode 로 복귀.    */
static void enter_snapshot_from_direct(void)
{
    ui_state.prev_non_active_mode = ui_state.mode;
    BOOLEAN from_running = (ui_state.mode == UI_MODE_RUNNING);
    if (from_running)
        enter_pause_from_running();
    ui_state.mode = UI_MODE_SNAPSHOT;
    if (from_running) settle_guest_pause();
    snapshot_from_setup  = FALSE;
    snapshot_from_direct = TRUE;
    ui_snapshot_enter();
    cursor_focus_to_snapshot();
    fb_clear(0x000000);
    serial_printf("[ui] SNAPSHOT (from %s direct)\n",
                  ui_state.prev_non_active_mode == UI_MODE_RUNNING
                      ? "RUNNING" : "PAUSED_NO_UI");
}

/* SNAPSHOT 을 탈출하는 두 경로 — Setup 과 대칭. */
static void leave_snapshot_to_active(void)
{
    ui_snapshot_leave();
    ui_state.mode           = UI_MODE_ACTIVE;
    ui_state.selected_index = first_selectable();
    sync_pause_label();
    cursor_focus_to_menu();
    /* SNAPSHOT 풀스크린이 hypervisor_surface.used 를 720×400 으로 채워
     * 둔 상태.  모드만 ACTIVE 로 바꾸고 dirty=TRUE 로 미루면 다음 ui_tick
     * 의 draw_layer1_menu 가 used 를 박스 영역으로 줄이기 전 한 프레임
     * 동안 compositor 가 LAYER_OVERLAY 로 풀스크린 잔재를 게스트 위에
     * 덧씌운다.  enter 의 동기 render 와 짝 — 즉시 메뉴 redraw 로 used
     * 를 박스로 축소. */
    draw_layer1_menu();
    ui_state.dirty = FALSE;
    fb_clear(0x000000);
    serial_print("[ui] leave SNAPSHOT → ACTIVE\n");
}

/* SNAPSHOT → SETUP (Layer 3 → Layer 2 pop).  Setup 상태 보존, mode 만
 * 전이.  screenshot 의 leave_screenshot_to_setup 와 동일 골격. */
static void leave_snapshot_to_setup(void)
{
    ui_snapshot_leave();
    snapshot_from_setup = FALSE;
    ui_state.mode = UI_MODE_SETUP;
    cursor_focus_to_setup();
    ui_setup_render_now();
    fb_clear(0x000000);
    serial_print("[ui] leave SNAPSHOT → SETUP\n");
}

static void leave_snapshot_direct(void)
{
    ui_snapshot_leave();
    snapshot_from_setup = FALSE;
    ui_mode_t target = ui_state.prev_non_active_mode;
    /* Pre-VM SETUP → SNAPSHOT 으로 진입한 경우 entry 가 tsc_pause_begin 을
     * 부르지 않았으므로 tsc_pause_end 를 호출하면 pause_offset 에 거대한
     * 음수가 누적되어 tsc_now() 가 0 부근으로 점프 → vga_render 등
     * guest-clock 타이머의 next_tsc 가 미래에 멀리 있어 수 초간 화면이
     * 검정인 채 멈춘다 (leave_setup_direct 와 같은 비대칭).  ACTIVE 경유
     * 진입에선 ACTIVE 가 이미 pause 를 시작했으므로 정상 unpause. */
    if (target == UI_MODE_RUNNING && !ui_setup_is_pre_vm()) {
        swallow_overlay_dismiss_keys();
        exit_pause_to_running();
    }
    ui_state.mode = target;
    clear_overlay_used();
    if (guest_surface.pixels)
        surface_dirty_mark(&guest_surface, 0, guest_surface.h);
    fb_clear(0x000000);
    serial_printf("[ui] leave SNAPSHOT → %s (direct)\n",
                  target == UI_MODE_RUNNING ? "RUNNING" : "PAUSED_NO_UI");
}

/* SETUP → HOSTLOG (Layer 3).  Setup state 는 보존 — leave_setup_* 안 부르고
 * mode 만 전이.  Host Log 가 hypervisor_surface 풀스크린 차지. */
static void enter_hostlog_from_setup(void)
{
    hostlog_from_direct = FALSE;
    ui_state.mode = UI_MODE_HOSTLOG;
    cursor_focus_to_hostlog();
    ui_hostlog_enter();
    fb_clear(0x000000);
    serial_print("[ui] HOSTLOG (from SETUP)\n");
}

/* HOSTLOG → SETUP (Esc / Alt-X).  Setup 의 hypervisor_surface 를 다시
 * 그리도록 mark_dirty 만 — current_form / selected_item 은 그대로. */
static void leave_hostlog_to_setup(void)
{
    ui_hostlog_leave();
    ui_state.mode = UI_MODE_SETUP;
    cursor_focus_to_setup();
    ui_setup_render_now();
    fb_clear(0x000000);
    serial_print("[ui] leave HOSTLOG → SETUP\n");
}

/* HOSTLOG → prev_non_active_mode (핫키).  Setup·Snapshot 의 direct 경로와
 * 동일.  prev=RUNNING 이면 pause 종료, prev=PAUSED_NO_UI 면 그대로.
 * Pre-VM SETUP → HOSTLOG 진입엔 tsc_pause_begin 짝이 없으므로 동일 가드. */
static void leave_hostlog_direct(void)
{
    ui_hostlog_leave();
    ui_mode_t target = ui_state.prev_non_active_mode;
    if (target == UI_MODE_RUNNING && !ui_setup_is_pre_vm()) {
        swallow_overlay_dismiss_keys();
        exit_pause_to_running();
    }
    ui_state.mode = target;
    clear_overlay_used();
    if (guest_surface.pixels)
        surface_dirty_mark(&guest_surface, 0, guest_surface.h);
    fb_clear(0x000000);
    serial_printf("[ui] leave HOSTLOG → %s (direct)\n",
                  target == UI_MODE_RUNNING ? "RUNNING" : "PAUSED_NO_UI");
}

/* SETUP → EXEC (Layer 3).  HOSTLOG 와 같은 패턴 — Setup state 보존. */
static void enter_exec_from_setup(void)
{
    exec_from_direct = FALSE;
    ui_state.mode = UI_MODE_EXEC;
    cursor_focus_to_exec();
    ui_exec_enter();
    fb_clear(0x000000);
    serial_print("[ui] EXEC (from SETUP)\n");
}

static void leave_exec_to_setup(void)
{
    ui_exec_leave();
    ui_state.mode = UI_MODE_SETUP;
    cursor_focus_to_setup();
    ui_setup_render_now();
    fb_clear(0x000000);
    serial_print("[ui] leave EXEC → SETUP\n");
}

static void leave_exec_direct(void)
{
    ui_exec_leave();
    ui_mode_t target = ui_state.prev_non_active_mode;
    /* Pre-VM SETUP 진입 시 tsc_pause_begin 짝 없음 — 가드. */
    if (target == UI_MODE_RUNNING && !ui_setup_is_pre_vm()) {
        swallow_overlay_dismiss_keys();
        exit_pause_to_running();
    }
    ui_state.mode = target;
    clear_overlay_used();
    if (guest_surface.pixels)
        surface_dirty_mark(&guest_surface, 0, guest_surface.h);
    fb_clear(0x000000);
    serial_printf("[ui] leave EXEC → %s (direct)\n",
                  target == UI_MODE_RUNNING ? "RUNNING" : "PAUSED_NO_UI");
}

/* SETUP → MACROAPP (Layer 3 · DESIGN-MACRO §11) — Setup state kept, as for the other Layer 3 apps. */
static BOOLEAN macroapp_from_direct;

static void enter_macroapp_from_setup(void)
{
    macroapp_from_direct = FALSE;
    ui_state.mode = UI_MODE_MACROAPP;
    cursor_focus_to_macroapp();
    ui_macroapp_enter();
    fb_clear(0x000000);
    serial_print("[ui] MACROAPP (from SETUP)\n");
}

static void leave_macroapp_to_setup(void)
{
    ui_macroapp_leave();
    ui_state.mode = UI_MODE_SETUP;
    cursor_focus_to_setup();
    ui_setup_render_now();
    fb_clear(0x000000);
    serial_print("[ui] leave MACROAPP → SETUP\n");
}

static void leave_macroapp_direct(void)
{
    ui_macroapp_leave();
    ui_mode_t target = ui_state.prev_non_active_mode;
    if (target == UI_MODE_RUNNING && !ui_setup_is_pre_vm()) {
        swallow_overlay_dismiss_keys();
        exit_pause_to_running();
    }
    ui_state.mode = target;
    clear_overlay_used();
    if (guest_surface.pixels)
        surface_dirty_mark(&guest_surface, 0, guest_surface.h);
    fb_clear(0x000000);
    serial_printf("[ui] leave MACROAPP → %s (direct)\n",
                  target == UI_MODE_RUNNING ? "RUNNING" : "PAUSED_NO_UI");
}

/* SETUP → MEMVIEW (Layer 3). */
static void enter_memview_from_setup(void)
{
    memview_from_direct = FALSE;
    ui_state.mode = UI_MODE_MEMVIEW;
    cursor_focus_to_memview();
    ui_memview_enter();
    fb_clear(0x000000);
    serial_print("[ui] MEMVIEW (from SETUP)\n");
}

static void leave_memview_to_setup(void)
{
    ui_memview_leave();
    ui_state.mode = UI_MODE_SETUP;
    cursor_focus_to_setup();
    ui_setup_render_now();
    fb_clear(0x000000);
    serial_print("[ui] leave MEMVIEW → SETUP\n");
}

static void leave_memview_direct(void)
{
    ui_memview_leave();
    ui_mode_t target = ui_state.prev_non_active_mode;
    /* Pre-VM SETUP 진입 시 tsc_pause_begin 짝 없음 — 가드. */
    if (target == UI_MODE_RUNNING && !ui_setup_is_pre_vm()) {
        swallow_overlay_dismiss_keys();
        exit_pause_to_running();
    }
    ui_state.mode = target;
    clear_overlay_used();
    if (guest_surface.pixels)
        surface_dirty_mark(&guest_surface, 0, guest_surface.h);
    fb_clear(0x000000);
    serial_printf("[ui] leave MEMVIEW → %s (direct)\n",
                  target == UI_MODE_RUNNING ? "RUNNING" : "PAUSED_NO_UI");
}

/* Esc out of an Inspection app: to Setup, or to the guest when a hotkey opened it. */
static void leave_hostlog_back(void) { if (hostlog_from_direct) leave_hostlog_direct(); else leave_hostlog_to_setup(); }
static void leave_exec_back(void)    { if (exec_from_direct)    leave_exec_direct();    else leave_exec_to_setup(); }
static void leave_memview_back(void) { if (memview_from_direct) leave_memview_direct(); else leave_memview_to_setup(); }

/* RUNNING / PAUSED_NO_UI → a full-screen mode, by hotkey (the Snapshot direct path's
 * shape): freeze the guest if it ran, remember where to return. */
static BOOLEAN direct_pause_begin(void)
{
    if (ui_state.mode != UI_MODE_RUNNING && ui_state.mode != UI_MODE_PAUSED_NO_UI) return FALSE;
    ui_state.prev_non_active_mode = ui_state.mode;
    if (ui_state.mode == UI_MODE_RUNNING) enter_pause_from_running();
    return TRUE;
}

/* SETUP → USB Device Defaults (Layer 3). */
static void enter_usbdisks_from_setup(void)
{
    ui_state.mode = UI_MODE_USBDISKS;
    cursor_focus_to_usbdisks();
    ui_usbdisks_enter();
    fb_clear(0x000000);
    serial_print("[ui] USBDISKS (from SETUP)\n");
}

static void leave_usbdisks_to_setup(void)
{
    ui_state.mode = UI_MODE_SETUP;
    cursor_focus_to_setup();
    ui_setup_render_now();
    fb_clear(0x000000);
    serial_print("[ui] leave USBDISKS → SETUP\n");
}

/* Image from Screen (§11.4 · ui_mscreen.c) — the macro editor's helper, opened only from the editor (F2 Insert).  The
 * guest stays paused; the helper shows its own copy of the picture.  Done or given up, it is back to the editor, which
 * shows the code in its Insert Code box (Back there opens the helper again, as it was). */
static INT32   mscreen_app_cx, mscreen_app_cy;

static void enter_mscreen_from_app(void)
{
    input_router_get_cursor(&mscreen_app_cx, &mscreen_app_cy);
    if (!ui_mscreen_enter()) { ui_macroapp_pick_done(); return; }   /* a toast said why — the editor stays */
    ui_state.mode = UI_MODE_MSCREEN;
    cursor_focus_to_mscreen();
    fb_clear(0x000000);
    serial_print("[ui] MSCREEN (from MACROAPP)\n");
}

static void leave_mscreen_to_app(void)
{
    ui_mscreen_leave();
    ui_state.mode = UI_MODE_MACROAPP;
    cursor_focus_to_macroapp();
    input_router_set_cursor(mscreen_app_cx, mscreen_app_cy);
    ui_macroapp_pick_done();
    fb_clear(0x000000);
    serial_print("[ui] leave MSCREEN → MACROAPP\n");
}


/* SETUP → SCREENSHOT (Layer 3). */
static void enter_screenshot_from_setup(void)
{
    ui_state.mode = UI_MODE_SCREENSHOT;
    screenshot_from_setup  = TRUE;
    screenshot_from_direct = FALSE;
    cursor_focus_to_screenshot();
    ui_screenshot_enter();
    fb_clear(0x000000);
    serial_print("[ui] SCREENSHOT (from SETUP)\n");
}

/* RUNNING / PAUSED_NO_UI → SCREENSHOT (hotkey 직행 — Layer 1 건너뜀).
 * Snapshot 의 from_direct 경로와 같은 결.                                */
static void enter_screenshot_from_direct(void)
{
    ui_state.prev_non_active_mode = ui_state.mode;
    BOOLEAN from_running = (ui_state.mode == UI_MODE_RUNNING);
    if (from_running)
        enter_pause_from_running();
    ui_state.mode = UI_MODE_SCREENSHOT;
    if (from_running) settle_guest_pause();
    screenshot_from_setup  = FALSE;
    screenshot_from_direct = TRUE;
    cursor_focus_to_screenshot();
    ui_screenshot_enter();
    fb_clear(0x000000);
    serial_printf("[ui] SCREENSHOT (from %s direct)\n",
                  ui_state.prev_non_active_mode == UI_MODE_RUNNING
                      ? "RUNNING" : "PAUSED_NO_UI");
}

static void leave_screenshot_to_setup(void)
{
    ui_screenshot_leave();
    ui_state.mode = UI_MODE_SETUP;
    cursor_focus_to_setup();
    ui_setup_render_now();
    fb_clear(0x000000);
    serial_print("[ui] leave SCREENSHOT → SETUP\n");
}

static void leave_screenshot_direct(void)
{
    ui_screenshot_leave();
    ui_mode_t target = ui_state.prev_non_active_mode;
    /* Pre-VM SETUP 진입 시 tsc_pause_begin 짝 없음 — 가드. */
    if (target == UI_MODE_RUNNING && !ui_setup_is_pre_vm()) {
        swallow_overlay_dismiss_keys();
        exit_pause_to_running();
    }
    ui_state.mode = target;
    clear_overlay_used();
    if (guest_surface.pixels)
        surface_dirty_mark(&guest_surface, 0, guest_surface.h);
    fb_clear(0x000000);
    serial_printf("[ui] leave SCREENSHOT → %s (direct)\n",
                  target == UI_MODE_RUNNING ? "RUNNING" : "PAUSED_NO_UI");
}

static void activate_pause_resume(void)
{
    ui_mode_t target = (ui_state.prev_non_active_mode == UI_MODE_RUNNING)
                           ? UI_MODE_PAUSED_NO_UI
                           : UI_MODE_RUNNING;
    leave_active(target);
}

/* Decimal formatter — append `v` to `buf` at `*i`, NUL-terminate.  Used
 * by invoke_screen_capture to format the "X MB free" portion of the
 * disk-full modal. */
static void format_uint(char *buf, UINTN cap, UINTN *i, UINT64 v)
{
    char tmp[20];
    UINT32 n = 0;
    if (v == 0) tmp[n++] = '0';
    while (v && n < sizeof(tmp)) { tmp[n++] = (char)('0' + v % 10); v /= 10; }
    while (n-- > 0 && *i + 1 < cap) buf[(*i)++] = tmp[n];
    if (*i < cap) buf[*i] = 0;
}

/* Layer 1 메뉴 → screenshot_capture.  성공 = 비모달 토스트 (3초),
 * 실패 = fatal modal.  메뉴는 ACTIVE 그대로 유지 — 사용자가 명시적으로
 * Continue / Esc 로 나갈 때까지 열려 있다 (design doc §캡처 액션).
 * input_router 의 user-binding hotkey (Take Screenshot) 도 같은 경로
 * 공유 — 아래 ui_request_screenshot_capture() public wrapper.            */
static void invoke_screen_capture(void)
{
    char path[SCREENSHOT_PATH_MAX] = {0};
    EFI_STATUS st = screenshot_capture(path, sizeof(path));

    if (!EFI_ERROR(st)) {
        /* "Saved: \SCREENSHOT\SHOTnnn.PNG" — toast TOAST_MAX_LEN 안에 들어감. */
        char msg[64];
        const char *prefix = "Saved: ";
        UINTN i = 0;
        while (prefix[i] && i + 1 < sizeof(msg)) { msg[i] = prefix[i]; i++; }
        for (UINTN k = 0; path[k] && i + 1 < sizeof(msg); k++) msg[i++] = path[k];
        msg[i] = 0;
        ui_toast_show(msg);
        return;
    }

    /* 실패 분기 — 사용자에게 원인 + 자유 공간 알림.  ENOSPC 경로는
     * design doc 의 "Couldn't save screenshot.  Partition has N MB free." */
    char body[96];
    UINTN i = 0;
    const char *reason;
    switch (st) {
    case EFI_NOT_READY:
        reason = "Metadata partition is not mounted."; break;
    case EFI_VOLUME_FULL:
        reason = "All 1000 SHOT###.PNG slots are in use."; break;
    case EFI_OUT_OF_RESOURCES:
        reason = "PNG encoder ran out of memory."; break;
    case EFI_INVALID_PARAMETER:
        reason = "Active surface is empty."; break;
    case EFI_DEVICE_ERROR:
    default:
        reason = "Couldn't write to the metadata partition."; break;
    }
    while (reason[i] && i + 1 < sizeof(body)) { body[i] = reason[i]; i++; }
    if (i + 1 < sizeof(body)) body[i++] = ' ';

    /* "X MB free" 부분. */
    UINT64 free_mb = meta_free_bytes() / (1024ULL * 1024ULL);
    const char *part = "Partition has ";
    for (UINTN k = 0; part[k] && i + 1 < sizeof(body); k++) body[i++] = part[k];
    format_uint(body, sizeof(body), &i, free_mb);
    const char *suffix = " MB free.";
    for (UINTN k = 0; suffix[k] && i + 1 < sizeof(body); k++) body[i++] = suffix[k];
    body[i] = 0;

    /* Standalone (take_shot hotkey) trigger: the user binding fires only in
     * RUNNING / PAUSED_NO_UI (input_router dispatch_user), and in those modes
     * ui_tick discards UI events — so a modal would float over a still-running
     * guest with no way to dismiss it except the Ctrl+Alt+Pause toggle.  Enter
     * ACTIVE first: that freezes the guest (ui_is_guest_paused == mode !=
     * RUNNING) and routes input to the modal via the ACTIVE tick.  Ctrl+Alt+Pause
     * / Continue then resumes to prev_non_active_mode (the RUNNING we came
     * from).  Menu-triggered captures are already ACTIVE, so this is a no-op. */
    if (ui_state.mode == UI_MODE_RUNNING ||
        ui_state.mode == UI_MODE_PAUSED_NO_UI)
        enter_active();

    ui_modal_info("Screen capture", body);
}

static void qmenu_build(ui_qmenu_t which);

/* A box of another size where the menu is: what it covered comes back first. */
static void menu_replaced(void)
{
    clear_overlay_used();
    if (guest_surface.pixels) surface_dirty_mark(&guest_surface, 0, guest_surface.h);
    fb_clear(0x000000);
    cursor_focus_to_menu();
    ui_state.dirty = TRUE;
}

static void qmenu_open(ui_qmenu_t which)
{
    qmenu_build(which);
    ui_state.selected_index = first_selectable();
    /* Start on the current choice, when the menu has one.  성능 메뉴는 Fast Forward 의 현재 값에서 (Engine 은 맨 위지만 바꿀 일이 드물다). */
    for (UINT8 i = 0; i < menu_count; i++)
        if (menu_items[i].marked && which != UI_QMENU_MEDIA && (which != UI_QMENU_PERF || menu_items[i].qvar == QV_FF)) { ui_state.selected_index = i; break; }
    menu_replaced();
}

/* Esc · right click: one step back — to the menu a quick menu was opened from, else to the guest. */
static void menu_back(void)
{
    if (!qmenu_from_menu) { activate_continue(); return; }
    qmenu_from_menu = FALSE;
    const ui_qmenu_t from = g_qmenu;
    show_layer1();
    for (UINT8 i = 0; i < menu_count; i++)
        if (menu_items[i].action == ITEM_ACTION_QMENU && menu_items[i].qval == (INT8)from) ui_state.selected_index = i;
    menu_replaced();
}

static void eject_drive(UINT8 which)
{
    const char *msg = ui_setup_media_eject(which);
    activate_continue();
    if (msg) ui_toast_show(msg);
}

static void activate_selected(void)
{
    if (ui_state.selected_index >= menu_count) return;
    const menu_item_t *it = &menu_items[ui_state.selected_index];
    const char *msg = NULL;

    switch (it->action) {
    case ITEM_ACTION_CONTINUE:
        activate_continue();
        break;
    case ITEM_ACTION_PAUSE_RESUME:
        activate_pause_resume();
        break;
    case ITEM_ACTION_SCREEN_CAPTURE:
        invoke_screen_capture();
        break;
    case ITEM_ACTION_VIDEO_CAPTURE:
        /* back to the guest first — what the user wants to record is the PC, not the menu
         * (a start failure re-enters ACTIVE for its modal) */
        activate_continue();
        ui_request_video_capture_toggle();
        break;
    case ITEM_ACTION_SNAPSHOT:
        enter_snapshot();
        break;
    case ITEM_ACTION_SETUP:
        enter_setup();
        break;
    /* Quick menus: apply, then back to the guest (or straight to the Picker). */
    case ITEM_ACTION_QSET:
        msg = ui_setup_quick_set((quick_var_t)it->qvar, it->qval);
        activate_continue();
        if (msg) ui_toast_show(msg);
        break;
    case ITEM_ACTION_QCYCLE: {
        int n = it->qval > 0 ? it->qval : 2;
        msg = ui_setup_quick_set((quick_var_t)it->qvar,
                                 (ui_setup_quick_get((quick_var_t)it->qvar) + 1) % n);
        activate_continue();
        if (msg) ui_toast_show(msg);
        break;
    }
    case ITEM_ACTION_QMENU:                   /* another box in the same place */
        qmenu_open((ui_qmenu_t)it->qval);
        qmenu_from_menu = TRUE;
        break;
    case ITEM_ACTION_QUSB:
        msg = usb_auto_toggle(&qmenu_usb[it->qval]);
        activate_continue();
        if (msg) ui_toast_show(msg);
        break;
    case ITEM_ACTION_QMEDIA_CHANGE:
        activate_continue();
        ui_request_media_picker((UINT8)it->qval);
        break;
    default:
        break;
    }
}

/* ================================================================== */
/* Mouse hit-test + event handling                                     */
/* ================================================================== */

/* 주어진 hypervisor-surface 좌표 (px, py) 가 어느 메뉴 항목 위에 있는지.
 * 없으면 -1. divider / 박스 바깥은 -1. */
static INT32 hit_test_menu_row(INT32 px, INT32 py)
{
    UINT32 item_cy   = BOX_CELL_Y + 3;
    INT32  x_min_px  = (BOX_CELL_X + 1) * UI_CELL_W;            /* 박스 내부 */
    INT32  x_max_px  = (BOX_CELL_X + BOX_CELL_W - 1) * UI_CELL_W;
    if (px < x_min_px || px >= x_max_px) return -1;

    for (UINT32 i = menu_top; i < (UINT32)menu_top + MENU_ROWS; i++) {
        if (!index_is_selectable((UINT8)i)) continue;
        INT32 y_min = (INT32)((item_cy + i - menu_top) * UI_CELL_H);
        INT32 y_max = y_min + (INT32)UI_CELL_H;
        if (py >= y_min && py < y_max)
            return (INT32)i;
    }
    return -1;
}

/* Layer 1 (ACTIVE) 메뉴의 overlay traits — 모든 오버레이와 동일 정책. */
static const ui_overlay_traits_t layer1_traits = {
    .right_click_dismisses = TRUE,
};

/* §cpu-slow — the stepping row shows the next faster (+1) / slower (-1) value; nothing is applied until Enter or a click on
 * the value itself, like every other row here (Esc leaves it as it was).  The bullet stays with the value in force. */
static void step_row(menu_item_t *it, int dir)
{
    INT32 k = 0;
    while (k < CPU_SPEED_LADDER_N && cpu_speed_ladder[k] != (UINT8)it->qval) k++;
    k -= dir;
    if (k < 0 || k >= CPU_SPEED_LADDER_N) return;
    it->qval = (INT8)cpu_speed_ladder[k];
    it->marked = it->qval == ui_setup_quick_get((quick_var_t)it->qvar);
    ui_setup_cpu_speed_name((UINT8)it->qval, qmenu_text[it - qmenu_items][1], sizeof qmenu_text[0][1]);
    ui_state.dirty = TRUE;
}

static void handle_mouse_button(UINT8 button, BOOLEAN down)
{
    if (!down) return;

    /* 우클릭 = traits 가 허용하면 메뉴 dismiss (Continue 등가).  Esc /
     * 핫키와 같은 결과. */
    if (button == 1) {
        if (layer1_traits.right_click_dismisses)
            menu_back();
        return;
    }
    if (button != 0) return;

    INT32 cx, cy;
    input_router_get_cursor(&cx, &cy);
    /* cursor 는 menu-local, hit_test 는 hypervisor 좌표 — 평행이동. */
    INT32 hit = hit_test_menu_row(cx + (INT32)(BOX_CELL_X * UI_CELL_W),
                                  cy + (INT32)(BOX_CELL_Y * UI_CELL_H));
    if (hit < 0) return;

    ui_state.selected_index = (UINT8)hit;
    ui_state.dirty = TRUE;
    if (menu_items[hit].step) {        /* the arrows (and the two cells inside them) step; the value applies */
        INT32 col = cx / (INT32)UI_CELL_W - 5;
        if (col <= 2)          { step_row(&menu_items[hit], -1); return; }
        if (col >= STEP_W - 3) { step_row(&menu_items[hit], +1); return; }
    }
    if (menu_items[hit].eject && cx / (INT32)UI_CELL_W >= (INT32)BOX_CELL_W - 5) { eject_drive((UINT8)menu_items[hit].qval); return; }
    /* Enter 키 경로와 달리 activation 키를 guest 에 흘릴 위험이 없음 —
     * 클릭은 scancode 가 아니라 별도 이벤트. swallow 불필요. */
    activate_selected();
}

/* cursor 위치 변화에 따라 hover selection 갱신.  cursor 가 *움직였을 때만*
 * 갱신 — 정지 상태에선 키보드 ↑↓ 로 바꾼 selection 을 덮어쓰지 않는다.
 * (cursor 는 60Hz 로 폴링되므로 움직이지 않으면 매번 같은 row 가 나오고,
 * 그걸 그대로 selected 에 써버리면 키보드 입력이 묻힌다.) */
static void update_hover(void)
{
    static INT32   last_cx;
    static INT32   last_cy;
    static BOOLEAN last_valid;

    INT32 cx, cy;
    input_router_get_cursor(&cx, &cy);
    if (last_valid && cx == last_cx && cy == last_cy)
        return;
    last_cx = cx;
    last_cy = cy;
    last_valid = TRUE;

    /* cursor 는 menu-local, hit_test 는 hypervisor 좌표 — 평행이동. */
    INT32 hit = hit_test_menu_row(cx + (INT32)(BOX_CELL_X * UI_CELL_W),
                                  cy + (INT32)(BOX_CELL_Y * UI_CELL_H));
    if (hit >= 0 && (UINT8)hit != ui_state.selected_index) {
        ui_state.selected_index = (UINT8)hit;
        ui_state.dirty = TRUE;
    }
}

/* ================================================================== */
/* Input handling (from input_router UI event queue)                   */
/* ================================================================== */

/* PS/2 Set 1 make code → ASCII lower-case letter, 또는 0.  핫키 매칭용. */
static char scancode_to_letter(UINT16 key)
{
    if (KBD_KEY_IS_E0(key) || key == KBD_KEY_PAUSE) return 0;

    /* 0x10..0x19 = Q W E R T Y U I O P, 0x1E..0x26 = A..L, 0x2C..0x32 = Z..M */
    static const char row_qwerty[] = "qwertyuiop";  /* 0x10..0x19 */
    static const char row_asdf[]   = "asdfghjkl";   /* 0x1E..0x26 */
    static const char row_zxcv[]   = "zxcvbnm";     /* 0x2C..0x32 */

    UINT8 sc = (UINT8)(key & 0xFF);
    if (sc >= 0x10 && sc <= 0x19) return row_qwerty[sc - 0x10];
    if (sc >= 0x1E && sc <= 0x26) return row_asdf[sc - 0x1E];
    if (sc >= 0x2C && sc <= 0x32) return row_zxcv[sc - 0x2C];
    return 0;
}

/* 메뉴 항목을 실행시킨 키(Enter, 'R' for Resume 등)를 held bitmap 에서 치운다.
 * guest 는 그 키의 make 를 본 적이 없으니 held 로 기억할 이유가 없다.  이후 real
 * keyup 이 와도 sc_push(break) 는 무해(release-without-press).
 * ※예전엔 ACTIVE → RUNNING 전이가 held 전부에 대해 make 를 재주입해서, 이걸 안
 * 치우면 메뉴 소비와 guest 입력이 이중 처리됐다.  그 재주입은 없어졌고(복귀 경로는
 * ENTER 시점에 담아둔 집합의 break 만 낸다) 지금은 bitmap 정직성 유지가 목적이다. */
static void swallow_activation_key(UINT16 key)
{
    kbd_dev_force_release(key);
}

static void handle_key(UINT16 key, BOOLEAN down)
{
    if (!down) return;  /* 현재는 key down 만 반응 */

    if (KBD_KEY_IS_E0(key)) {
        switch (KBD_KEY_CODE(key)) {
        case 0x48:  /* ↑ */
            ui_state.selected_index = navigate(ui_state.selected_index, -1);
            ui_state.dirty = TRUE;
            return;
        case 0x50:  /* ↓ */
            ui_state.selected_index = navigate(ui_state.selected_index, +1);
            ui_state.dirty = TRUE;
            return;
        case 0x4B:  /* ← slower */
        case 0x4D:  /* → faster */
            if (menu_items[ui_state.selected_index].step)
                step_row(&menu_items[ui_state.selected_index], KBD_KEY_CODE(key) == 0x4D ? +1 : -1);
            return;
        case 0x53:  /* Del */
            if (menu_items[ui_state.selected_index].eject) eject_drive((UINT8)menu_items[ui_state.selected_index].qval);
            return;
        default:
            return;
        }
    }

    UINT8 sc = (UINT8)(key & 0xFF);
    if (sc == 0x01) {  /* Esc = one step back */
        swallow_activation_key(key);
        menu_back();
        return;
    }
    if (sc == 0x1C) {  /* Enter */
        swallow_activation_key(key);
        activate_selected();
        return;
    }

    /* 핫키 글자 매칭 */
    char letter = scancode_to_letter(key);
    if (letter) {
        for (UINT8 i = 0; i < menu_count; i++) {
            if (!index_is_selectable(i)) continue;
            if (item_hotkey(&menu_items[i]) == letter) {
                swallow_activation_key(key);
                ui_state.selected_index = i;
                ui_state.dirty = TRUE;
                activate_selected();
                return;
            }
        }
    }
}

/* ================================================================== */
/* Public API                                                          */
/* ================================================================== */

void ui_init(void)
{
    /* 초기 mode = BOOT.  hypervisor_surface 위 vintage POST 화면이
     * compositor 의 LAYER_HYPERVISOR_ONLY 로 직출.  ui_leave_boot() 가
     * vcpu 직전에 RUNNING 으로 전이. */
    ui_state.mode                 = UI_MODE_BOOT;
    ui_state.prev_non_active_mode = UI_MODE_RUNNING;
    ui_state.selected_index       = first_selectable();
    ui_state.dirty                = FALSE;

    sync_pause_label();
    /* Vintage POST surface 초기화 — clear + used = 720x400 + body cursor
     * reset.  헤더/하단 슬롯의 비주얼 (로고, 빌드 ID, DEL 힌트) 은 R2e
     * 가 ui_init 후 추가로 그림.  ACTIVE 진입 시엔 draw_layer1_menu 가
     * 같은 surface 위에 메뉴를 덧그려서 POST 화면 흔적은 가려짐. */
    ui_boot_init();

    /* Cursor 바운드 / 초기 위치는 첫 ACTIVE 진입 때 lazy 설정 — ui_init
     * 은 host_init (input_router_init 포함) 보다 먼저 호출되므로 여기서
     * 설정하면 router 에서 0 으로 리셋된다. */

    serial_print("[ui] initialized (BOOT) — vintage POST screen active\n");
}

/* No snapshot_register for the UI module — by design.  ui_state, cursor
 * focus, saved-menu position, etc. are all host UI workspace state, not
 * guest VM state, and have no business in a snapshot.  Persisting them
 * actively breaks loads: a snapshot taken while a UI overlay was up (e.g.
 * Snapshot Utility itself) would restore mode = UI_MODE_SNAPSHOT, which
 * the loader can't usefully drive because the overlay's own internals
 * (ss_state, setup state, …) are not part of the snapshot — they're
 * volatile by intent.
 *
 * Post-load UI state is whatever the current host session has: hotkey
 * load from RUNNING resumes in RUNNING; in-app load explicitly drops
 * back to prev_non_active_mode via leave_snapshot_direct; boot auto-load
 * runs while ui_state.mode is still BOOT, then ui_leave_boot transitions
 * it to RUNNING. */

/* A notice for the moment the PC first runs (ui_post_boot_notice) — shown once, over the stopped guest. */
static const char        *g_boot_notice_title;
static const char *const *g_boot_notice_lines;
static UINT32             g_boot_notice_n;
void ui_post_boot_notice(const char *title, const char *const *lines, UINT32 nlines)
{
    g_boot_notice_title = title; g_boot_notice_lines = lines; g_boot_notice_n = nlines;
}

static BOOLEAN g_boot_asking;                               /* §ro-run */
void    ui_boot_asking(BOOLEAN on) { g_boot_asking = on; }
BOOLEAN ui_boot_is_asking(void)    { return g_boot_asking && ui_state.mode == UI_MODE_BOOT; }

static void ui_tick_boot_ask(void)
{
    ui_event_t ev;
    if (ui_modal_is_visible() && cursor_focus != CURSOR_FOCUS_MODAL) cursor_focus_to_modal();
    while (input_router_poll_ui_event(&ev)) {
        if (ev.type == UI_EVENT_KEY) ui_modal_handle_key(ev.key.key, ev.key.down);
        else if (ev.type == UI_EVENT_MOUSE_BUTTON && ev.button.down && ev.button.button <= 1)
            ui_modal_handle_click(ev.button.button);
    }
    /* the pointer takes the focus only when it moves: the arrow keys work with it resting on a button */
    static INT32 lx = -1, ly = -1;
    INT32 cx, cy;
    input_router_get_cursor(&cx, &cy);
    if (cx != lx || cy != ly) { lx = cx; ly = cy; ui_modal_handle_hover(); }
}

void ui_leave_boot(void)
{
    if (ui_state.mode != UI_MODE_BOOT) return;
    ui_state.mode                 = UI_MODE_RUNNING;
    ui_state.prev_non_active_mode = UI_MODE_RUNNING;
    serial_print("[ui] BOOT -> RUNNING (guest take-over)\n");
    { extern void disp_t_takeover(void); disp_t_takeover(); }   /* §disp-t */
}
/* ui_tick — the notice waits until the guest has a screen to stand on: at BOOT -> RUNNING it has not set a video mode
 * yet (the canvas was 720x1 and the modal came out as a black window, 2026-11-26).  The guest stops under it
 * (enter_active — the screenshot modal's rule); OK, then Continue / the menu hotkey. */
static void boot_notice_poll(void)
{
    if (!g_boot_notice_lines || ui_state.mode != UI_MODE_RUNNING) return;
    UINT32 gw = guest_surface.used.w ? guest_surface.used.w : guest_surface.w;   /* the shown mode, not the allocation */
    UINT32 gh = guest_surface.used.h ? guest_surface.used.h : guest_surface.h;
    if (gw < 320 || gh < 200) return;
    enter_active();
    ui_modal_info_lines(g_boot_notice_title, g_boot_notice_lines, g_boot_notice_n, UI_MODAL_LINES_LEFT);
    serial_printf("[ui] boot notice: %a\n", (UINT64)(UINTN)g_boot_notice_title);
    g_boot_notice_lines = NULL;
}

void ui_state_set_setup(void)
{
    /* BOOT → SETUP, called by vmm_main on DEL pre-VM entry.  Sets prev_
     * non_active_mode so the existing leave_setup_to_active fallback
     * (Esc on top-level tab) lands somewhere sensible — RUNNING is the
     * post-vcpu-start mode the user would have continued to without
     * DEL, and Esc-from-Setup matches the "abandon Setup, just boot"
     * intent.  ui_state_set_setup intentionally doesn't go through
     * enter_active → enter_setup because that path expects ACTIVE
     * was previously entered (TSC pause already begun). */
    ui_state.mode                 = UI_MODE_SETUP;
    ui_state.prev_non_active_mode = UI_MODE_RUNNING;
    /* enter_setup 과 같은 cursor focus 셋업 — DEL 경로는 enter_setup 을
     * 거치지 않고 직접 mode 만 바꾸므로 여기서 명시적으로 호출.            */
    cursor_focus_to_setup();
    serial_print("[ui] BOOT -> SETUP (pre-VM DEL entry)\n");
}

void ui_state_set_manager(void)
{
    ui_state.mode                 = UI_MODE_MANAGER;
    ui_state.prev_non_active_mode = UI_MODE_MANAGER;
    serial_print("[ui] BOOT -> MANAGER\n");
}

/* ================================================================== */
/* Public API — input_router 의 user-binding hotkey dispatch 진입점.    */
/* ================================================================== */

void ui_request_snapshot_open(void)
{
    /* 풀스크린 mode 들 (SETUP / SNAPSHOT / SCREENSHOT / Layer 3) 에서는
     * no-op — 사용자가 다른 풀스크린 작업 중에 mode 가 튀는 걸 막음.
     * ACTIVE 면 메뉴 활성화와 동치 — enter_snapshot. */
    switch (ui_state.mode) {
    case UI_MODE_RUNNING:
    case UI_MODE_PAUSED_NO_UI:
        enter_snapshot_from_direct();
        break;
    case UI_MODE_ACTIVE:
        enter_snapshot();
        break;
    default:
        break;
    }
}

static void request_gallery_open(BOOLEAN videos)
{
    ui_screenshot_set_videos(videos);
    switch (ui_state.mode) {
    case UI_MODE_RUNNING:
    case UI_MODE_PAUSED_NO_UI:
        enter_screenshot_from_direct();
        break;
    case UI_MODE_ACTIVE:
        /* ACTIVE 에서는 Layer 1 메뉴를 닫고 direct entry — 메뉴에서 따로
         * Gallery 항목을 안 가져 mode 전이의 의미상 같음. */
        leave_active(ui_state.prev_non_active_mode);
        enter_screenshot_from_direct();
        break;
    default:
        break;
    }
}
void ui_request_screenshot_gallery_open(void) { request_gallery_open(FALSE); }
/* §vidcap — Open Video Folder: the same screen over VIDEO/. */
void ui_request_video_folder_open(void)       { request_gallery_open(TRUE); }

/* Hotkeys (DESIGN-SETUP-LAYOUT.md §3.7) — straight from the guest, no menu. */
void ui_request_setup_open(void)
{
    if (!direct_pause_begin()) return;
    BOOLEAN from_running = (ui_state.prev_non_active_mode == UI_MODE_RUNNING);
    ui_state.mode = UI_MODE_SETUP;
    if (from_running) settle_guest_pause();
    setup_from_direct = TRUE;
    ui_setup_enter();
    cursor_lazy_init();
    cursor_focus_to_setup();
    fb_clear(0x000000);
    serial_print("[ui] SETUP (hotkey)\n");
}

/* §picker-overlay — the pointer lives in the Picker's box, as the menu's does in the menu: outside is the paused guest. */
static void picker_cursor_clamp(void)
{
    rect_t r;
    INT32 cx, cy;
    ui_picker_rect_px(&r);
    INT32 x0 = (INT32)r.x, y0 = (INT32)r.y;
    INT32 x1 = x0 + (INT32)(r.w - UI_CELL_W) - 1, y1 = y0 + (INT32)(r.h - UI_CELL_H) - 1;   /* not the shadow */
    input_router_get_cursor(&cx, &cy);
    INT32 nx = cx < x0 ? x0 : cx > x1 ? x1 : cx, ny = cy < y0 ? y0 : cy > y1 ? y1 : cy;
    if (nx != cx || ny != cy) input_router_set_cursor(nx, ny);
}
static void picker_cursor_home(void)
{
    rect_t r;
    ui_picker_rect_px(&r);
    input_router_set_cursor((INT32)r.x, (INT32)r.y);
}

void ui_request_media_picker(UINT8 which)
{
    const char *why = NULL;
    if (ui_state.mode != UI_MODE_RUNNING && ui_state.mode != UI_MODE_PAUSED_NO_UI) return;
    if (!ui_setup_media_check(which, &why)) { if (why) ui_toast_show(why); return; }
    ui_setup_media_overlay(TRUE);       /* before the mode changes — not one frame of Setup's page */
    ui_request_setup_open();
    if (ui_state.mode == UI_MODE_SETUP) { picker_cursor_home(); ui_setup_open_media_oneshot(which); }
    else                                ui_setup_media_overlay(FALSE);
}

/* ---- Quick menus (2026-11-18 user: one hotkey to a small menu beats a hotkey
 * per value).  Built fresh on each open from the live values. ------------- */
static UINT8 qn;
static menu_item_t *q_add(void)
{
    if (qn >= QMENU_MAX) return &qmenu_items[QMENU_MAX - 1];
    menu_item_t *it = &qmenu_items[qn++];
    *it = (menu_item_t){ 0 };
    return it;
}
static void q_heading(const char *t) { menu_item_t *it = q_add(); it->heading = TRUE; it->label = t; }
static void q_divider(void)          { menu_item_t *it = q_add(); it->divider = TRUE; }
static void q_choice(const char *label, quick_var_t v, int val, BOOLEAN marked)
{
    menu_item_t *it = q_add();
    it->label = label; it->action = ITEM_ACTION_QSET;
    it->qvar = (UINT8)v; it->qval = (INT8)val; it->marked = marked;
}
static void q_cycle(const char *label, quick_var_t v, int nvals, const char *value)
{
    menu_item_t *it = q_add();
    it->label = label; it->action = ITEM_ACTION_QCYCLE;
    it->qvar = (UINT8)v; it->qval = (INT8)nvals; it->value = value;
}

static void qmenu_build(ui_qmenu_t which)
{
    qn = 0;
    g_qmenu = which;
    if (which == UI_QMENU_PERF) {
        int ff = ui_setup_quick_get(QV_FF), sp = ui_setup_quick_get(QV_CPU_SPEED), en = ui_setup_quick_get(QV_ENGINE);
        /* Engine 이 맨 위 (사용자 11-22) — 바꿀 일은 드물어 여는 자리는 Fast Forward (ui_request_quick_menu). */
        q_heading("Execution Engine");
        q_choice("JIT (Translated)", QV_ENGINE, 1, en == 1);
        q_choice("Host CPU (Direct)", QV_ENGINE, 2, en == 2);
        q_choice("Hybrid (Host CPU + JIT)", QV_ENGINE, 3, en == 3);
        q_divider();
        q_heading("Fast Forward");
        q_choice("Off", QV_FF, 1, ff == 1);
        q_choice("x2",  QV_FF, 2, ff == 2);
        q_choice("x4",  QV_FF, 4, ff == 4);
        q_choice("x8",  QV_FF, 8, ff == 8);
        if (en == 1 && sp != 0) {              /* CPU Speed 는 JIT 엔진의 하위 옵션 (DESIGN-HYBRID D1 — Setup 의 들여 쓴 행과 같은 규칙) · 이 판에서 n/a 면 숨김 */
            q_divider();
            q_heading("CPU Speed");
            /* §cpu-slow (2026-12-19 user) — eight speeds as rows would not fit a 640x350 game's screen: one row, ◄ ► */
            ui_setup_cpu_speed_name((UINT8)sp, qmenu_text[qn][1], sizeof qmenu_text[0][1]);
            menu_item_t *it = q_add();
            it->label = ""; it->value = qmenu_text[it - qmenu_items][1]; it->step = TRUE;
            it->action = ITEM_ACTION_QSET; it->qvar = QV_CPU_SPEED; it->qval = (INT8)sp; it->marked = TRUE;
        }
        menu_title = "Performance"; g_menu_w = 32;   /* «Hybrid (Host CPU + JIT)» 가 들어가게 (사용자 11-22 엔진 이름) */
    } else if (which == UI_QMENU_DISPLAY) {
        int st = ui_setup_quick_get(QV_STRETCH);
        q_heading("Stretch Mode");
        q_choice("Integer", QV_STRETCH, STRETCH_MODE_INTEGER, st == STRETCH_MODE_INTEGER);
        q_choice("Fit",     QV_STRETCH, STRETCH_MODE_FIT,     st == STRETCH_MODE_FIT);
        q_choice("Stretch", QV_STRETCH, STRETCH_MODE_STRETCH, st == STRETCH_MODE_STRETCH);
        q_divider();
        q_heading("Effects");
        q_cycle("Anti-aliasing", QV_AA,  2, ui_setup_quick_get(QV_AA)  ? "On" : "Off");
        q_cycle("CRT Effect",    QV_CRT, 2, ui_setup_quick_get(QV_CRT) ? "On" : "Off");
        q_cycle("Scanline",      QV_SCANLINE, 4, ui_setup_quick_strength_name(ui_setup_quick_get(QV_SCANLINE)));
        q_cycle("RGB Mask",      QV_RGB_MASK, 4, ui_setup_quick_strength_name(ui_setup_quick_get(QV_RGB_MASK)));
        menu_title = "Display"; g_menu_w = 32;
    } else {                                  /* what goes in and out now: one row a drive, one row a USB disk here */
        static ui_media_row_t rows[6];
        const UINT32 nr = ui_setup_media_list(rows, 6);
        const BOOLEAN has_usb = usb_ours();
        BOOLEAN any = FALSE;
        g_menu_w = 50;
        for (UINT32 i = 0; i < nr; i++) any |= rows[i].image[0] != 0;
        q_heading(!nr ? "No floppy or CD drive" : any ? "Drives (Enter: Change, Del: Eject)" : "Drives (Enter: Change)");
        for (UINT32 i = 0; i < nr; i++) {
            menu_item_t *it = q_add();
            char *t0 = qmenu_text[it - qmenu_items][0], *t1 = qmenu_text[it - qmenu_items][1];
            const char *base = rows[i].image;
            for (const char *p = base; *p; p++) if (*p == '/' || *p == '\\' || *p == ':') base = p + 1;
            it->eject = rows[i].image[0] != 0;
            snprintf(t0, sizeof qmenu_text[0][0], "%s", rows[i].name);
            snprintf(t1, sizeof qmenu_text[0][1], "%.*s", (int)(g_menu_w - 4 - 3 - 10 - 4), it->eject ? base : rows[i].by_itself[0] ? rows[i].by_itself : rows[i].empty);
            if (!it->eject && rows[i].by_itself[0]) {      /* it is taken out where it is */
                const size_t l = strlen(t1);
                snprintf(t1 + l, sizeof qmenu_text[0][1] - l, "%s", l + 7 < g_menu_w - 21 ? " (auto)" : "");
            }
            it->label = t0; it->value = t1;
            it->action = ITEM_ACTION_QMEDIA_CHANGE; it->qval = (INT8)rows[i].which;
        }
        if (has_usb) {
            const int n = usb_auto_list(qmenu_usb, USB_AUTO_ROWS);
            const usb_auto_row_t *usb = qmenu_usb;
            q_divider();
            q_heading(n ? "USB Devices (Enter: Give / Take Back)" : "No USB device to give");
            for (int i = 0; i < n && qn < QMENU_MAX; i++) {
                menu_item_t *it = q_add();
                it->value = !usb[i].in_guest ? "this PC" : usb[i].where[0] ? usb[i].where : "guest";
                elide_middle_to_cells(qmenu_text[qn - 1][0], sizeof qmenu_text[0][0], usb[i].name, g_menu_w - 4 - 3 - 2 - (UINT32)strlen(it->value));
                it->label = qmenu_text[qn - 1][0];
                it->marked = usb[i].in_guest;
                it->action = ITEM_ACTION_QUSB; it->qval = (INT8)i;
            }
        }
        menu_title = has_usb ? "Media & USB" : "Media";
    }
    menu_items = qmenu_items; menu_count = qn; menu_top = 0;
}

void ui_request_quick_menu(ui_qmenu_t which)
{
    if (ui_state.mode != UI_MODE_RUNNING && ui_state.mode != UI_MODE_PAUSED_NO_UI) return;
    enter_active();
    qmenu_open(which);
    serial_printf("[ui] quick menu %u\n", (UINT32)which);
}

void ui_request_inspect(UINT8 which)   /* 0 Host Log · 1 Execution State · 2 Memory */
{
    if (!direct_pause_begin()) return;
    BOOLEAN from_running = (ui_state.prev_non_active_mode == UI_MODE_RUNNING);
    cursor_lazy_init();
    if (which == 0) {
        ui_state.mode = UI_MODE_HOSTLOG; hostlog_from_direct = TRUE;
        if (from_running) settle_guest_pause();
        cursor_focus_to_hostlog(); ui_hostlog_enter();
    } else if (which == 1) {
        ui_state.mode = UI_MODE_EXEC; exec_from_direct = TRUE;
        if (from_running) settle_guest_pause();
        cursor_focus_to_exec(); ui_exec_enter();
    } else {
        ui_state.mode = UI_MODE_MEMVIEW; memview_from_direct = TRUE;
        if (from_running) settle_guest_pause();
        cursor_focus_to_memview(); ui_memview_enter();
    }
    fb_clear(0x000000);
    serial_printf("[ui] %a (hotkey)\n", (UINT64)(UINTN)(which == 0 ? "HOSTLOG" : which == 1 ? "EXEC" : "MEMVIEW"));
}

void ui_request_macroapp(void)
{
    if (!direct_pause_begin()) return;
    const BOOLEAN from_running = (ui_state.prev_non_active_mode == UI_MODE_RUNNING);
    cursor_lazy_init();
    ui_state.mode = UI_MODE_MACROAPP; macroapp_from_direct = TRUE;
    if (from_running) settle_guest_pause();
    cursor_focus_to_macroapp(); ui_macroapp_enter();
    fb_clear(0x000000);
    serial_print("[ui] MACROAPP (hotkey)\n");
}

/* §11.14 — the menu hotkey while recording input: no more notes, and back to the editor, whose Insert Code box takes
 * them (ui_macroapp_enter → macro_rec_finish). */
void ui_request_record_end(void)
{
    macro_rec_end();
    ui_macroapp_record_ended();
    ui_request_macroapp();
}

void ui_request_pause_toggle(void)
{
    if (ui_state.mode == UI_MODE_RUNNING) {
        enter_pause_from_running();
        ui_state.mode = UI_MODE_PAUSED_NO_UI;
        settle_guest_pause();
        sync_pause_label();
        serial_print("[ui] PAUSED_NO_UI (hotkey)\n");
    } else if (ui_state.mode == UI_MODE_PAUSED_NO_UI) {
        exit_pause_to_running();
        ui_state.mode = UI_MODE_RUNNING;
        sync_pause_label();
        if (guest_surface.pixels) surface_dirty_mark(&guest_surface, 0, guest_surface.h);
        serial_print("[ui] RUNNING (hotkey)\n");
    }
}

/* §vidcap — the L1 menu row and the Start / Stop Video Capture hotkey (DESIGN-VIDEO-CAPTURE §2).
 * Start: toast «Recording: VIDEO/VID007.MKV» · a failure = a modal like the screenshot's.
 * Stop: the encoder drains on its own thread; ui_tick (vidcap_poll) shows «Saved: …» when done. */
static char g_vidcap_fail[192];        /* a failed recording's modal body, until a mode can show it */

static void vidcap_modal(const char *body)
{
    if (ui_state.mode == UI_MODE_RUNNING || ui_state.mode == UI_MODE_PAUSED_NO_UI)
        enter_active();                     /* the guest stops under the modal (see invoke_screen_capture) */
    ui_modal_info("Video capture", body);
}

void ui_request_video_capture_toggle(void)
{
    char msg[192];
    if (vidcap_active()) {
        vidcap_request_stop(NULL);
        ui_toast_show("Video capture: saving...");
    } else if (vidcap_start(msg, sizeof msg)) {
        ui_toast_show(msg);
    } else {
        vidcap_modal(msg);
    }
    sync_pause_label();
    ui_state.dirty = TRUE;
}

/* Every ui_tick: a recording that finished (stop · snapshot load · failure) · the one a reset
 * carried over (OSA_VIDCAP_RESUME — host/reset.c: a reset re-runs the app, so the recording goes
 * on in a new file from the POST, DESIGN-VIDEO-CAPTURE §7.1). */
static void vidcap_tick(void)
{
    char msg[192];
    static BOOLEAN resume_checked;
    /* …once the guest is up: the first published frame — before it (the POST screen, the pacer
     * not yet on the ledger) G is still the host clock and jumps when the ledger takes over */
    if (!resume_checked && meta_is_mounted() && ui_state.mode == UI_MODE_RUNNING && gv_present_seq() != 0) {
        resume_checked = TRUE;
        if (getenv("OSA_VIDCAP_RESUME")) {
            unsetenv("OSA_VIDCAP_RESUME");
            if (vidcap_start(msg, sizeof msg)) {
                size_t n = strlen(msg);
                snprintf(msg + n, sizeof msg - n, " (after reset)");
                ui_toast_show(msg);
            } else snprintf(g_vidcap_fail, sizeof g_vidcap_fail, "%s", msg);
        }
    }
    int r = vidcap_poll(msg, sizeof msg);
    if (r == VIDCAP_POLL_SAVED) ui_toast_show(msg);
    else if (r == VIDCAP_POLL_FAILED) snprintf(g_vidcap_fail, sizeof g_vidcap_fail, "%s", msg);
    if (r != VIDCAP_POLL_NONE && ui_state.mode == UI_MODE_ACTIVE) { sync_pause_label(); ui_state.dirty = TRUE; }
    /* the modal waits for a mode that takes it (not over Setup or a Layer-3 app) */
    if (g_vidcap_fail[0] && !ui_modal_is_visible() &&
        (ui_state.mode == UI_MODE_RUNNING || ui_state.mode == UI_MODE_PAUSED_NO_UI ||
         ui_state.mode == UI_MODE_ACTIVE)) {
        vidcap_modal(g_vidcap_fail);
        g_vidcap_fail[0] = 0;
    }
}

void ui_request_screenshot_capture(void)
{
    /* mode 무관 — 현재 보이는 composite_surface 를 그대로 캡처.  guest /
     * Layer 1 / Setup / Layer 3 무엇이든 사용자가 보는 그림이 PNG 로 감.  */
    invoke_screen_capture();
}

static void leave_console(void);   /* fwd — defined below near ui_tick_console */

void ui_toggle(void)
{
    /* Modal 이 떠 있으면 mode 와 무관하게 modal 부터 dismiss.  Stacked
     * dismissal 시맨틱 — 가장 위 레이어 먼저 닫는다.  modal 은 메뉴의
     * 자식이 아니라 독립적으로 떠 있을 수 있는 별도 레이어이므로,
     * 메뉴를 빠져나가버리면 modal 이 입력 못 받는 상태로 남는다.
     * (현재는 modal 이 메뉴에서만 띄워지지만, 향후 게스트 이벤트나 시스템
     * 알림으로 standalone 으로 뜨는 modal 도 같은 로직으로 커버됨.) */
    if (ui_modal_is_visible()) {
        ui_modal_dismiss();
        return;
    }

    switch (ui_state.mode) {
    case UI_MODE_BOOT:
        /* Pre-VM 단계엔 핫키 무효 — guest 가 시작도 안 했고, Layer 1 도
         * runtime-only.  DEL 진입은 별도 경로 (R3) 로 처리. */
        break;
    case UI_MODE_RUNNING:
    case UI_MODE_PAUSED_NO_UI:
        enter_active();
        break;
    case UI_MODE_ACTIVE:
        activate_continue();  /* 핫키 = Continue */
        break;
    case UI_MODE_SETUP:
        /* Setup 에서는 핫키가 "하이퍼바이저 나가기" — Layer 1 건너뛰고
         * 바로 prev_non_active_mode 로 복귀. */
        leave_setup_direct();
        break;
    case UI_MODE_SNAPSHOT:
        /* Setup 과 동일 정책 — 핫키 = 즉시 prev 로 복귀. */
        leave_snapshot_direct();
        break;
    case UI_MODE_HOSTLOG:
        /* Layer 3 도 핫키 = 즉시 prev 로 복귀 (Setup·Snapshot 패턴). */
        leave_hostlog_direct();
        break;
    case UI_MODE_EXEC:
        leave_exec_direct();
        break;
    case UI_MODE_MACROAPP:                 /* the menu hotkey: to the guest (unsaved changes stay in the editor) */
        if (macroapp_from_direct) leave_macroapp_direct();
        else { ui_macroapp_leave(); ui_state.mode = UI_MODE_SETUP; leave_setup_direct(); }
        break;
    case UI_MODE_MEMVIEW:
        leave_memview_direct();
        break;
    case UI_MODE_SCREENSHOT:
        leave_screenshot_direct();
        break;
    case UI_MODE_USBDISKS:
        leave_usbdisks_to_setup();
        leave_setup_direct();
        break;
    case UI_MODE_MSCREEN:                  /* the menu hotkey: Pick Image gives up, then as from the editor */
        ui_mscreen_abandon();
        leave_mscreen_to_app();
        if (macroapp_from_direct) leave_macroapp_direct();
        else { ui_macroapp_leave(); ui_state.mode = UI_MODE_SETUP; leave_setup_direct(); }
        break;
    case UI_MODE_CONSOLE:
        leave_console();   /* 핫키 = 콘솔 나가기 (게스트 재개) */
        break;
    case UI_MODE_MANAGER:
        break;             /* 게스트가 없다 — 메뉴 핫키는 할 일이 없다 */
    }
}

/* SNAPSHOT 모드 전용 tick.  Setup tick 의 축약판 — Esc 처리 + 키 이벤트
 * 위임 + dirty 재드로우 + exit_request consume.  Modal 가 떠 있으면 모든
 * 입력을 모달로 라우팅 (Setup 패턴). */
static void ui_tick_snapshot(void)
{
    ui_event_t ev;

    /* Modal 가시성 전이 → cursor focus 전환 (Setup 패턴 미러링). */
    {
        BOOLEAN now_modal = ui_modal_is_visible();
        if (now_modal && cursor_focus != CURSOR_FOCUS_MODAL)
            cursor_focus_to_modal();
        else if (!now_modal && cursor_focus == CURSOR_FOCUS_MODAL)
            cursor_focus_restore_from_modal();
    }

    while (input_router_poll_ui_event(&ev)) {
        /* 모달 가시 시 입력 흡수. */
        if (ui_modal_is_visible()) {
            switch (ev.type) {
            case UI_EVENT_KEY:
                ui_modal_handle_key(ev.key.key, ev.key.down);
                break;
            case UI_EVENT_MOUSE_BUTTON:
                if (ev.button.down &&
                    (ev.button.button == 0 || ev.button.button == 1))
                    ui_modal_handle_click(ev.button.button);
                break;
            default: break;
            }
            continue;
        }

        if (ev.type == UI_EVENT_KEY && ev.key.down &&
            !KBD_KEY_IS_E0(ev.key.key) &&
            (UINT8)(ev.key.key & 0xFF) == 0x01 /* Esc */) {
            if (ui_snapshot_handle_escape()) {
                continue;
            }
            kbd_dev_force_release(ev.key.key);
            if      (snapshot_from_setup)  leave_snapshot_to_setup();
            else if (snapshot_from_direct) leave_snapshot_direct();
            else                           leave_snapshot_to_active();
            return;
        }
        if (ev.type == UI_EVENT_KEY) {
            ui_snapshot_handle_key(ev.key.key, ev.key.down);
        } else if (ev.type == UI_EVENT_MOUSE_BUTTON) {
            if (ev.button.down &&
                (ev.button.button == 0 || ev.button.button == 1)) {
                INT32 cx, cy;
                input_router_get_cursor(&cx, &cy);
                BOOLEAN consumed =
                    ui_snapshot_handle_click(cx, cy, ev.button.button);
                if (!consumed) {
                    if      (snapshot_from_setup)  leave_snapshot_to_setup();
                    else if (snapshot_from_direct) leave_snapshot_direct();
                    else                           leave_snapshot_to_active();
                    return;
                }
            }
        }
    }

    /* Hover follow — cursor 가 움직였을 때만 hit-test.  모달 가시 시엔
     * 모달이 hover 흡수. */
    {
        static INT32   last_cx;
        static INT32   last_cy;
        static BOOLEAN last_valid;
        INT32 cx, cy;
        input_router_get_cursor(&cx, &cy);
        if (!last_valid || cx != last_cx || cy != last_cy) {
            last_cx = cx;
            last_cy = cy;
            last_valid = TRUE;
            if (ui_modal_is_visible())
                ui_modal_handle_hover();
            else
                ui_snapshot_handle_hover(cx, cy);
        }
    }

    ui_snapshot_tick();
    switch (ui_snapshot_consume_exit_request()) {
    case UI_SNAPSHOT_EXIT_ACTIVE:
        if      (snapshot_from_setup)  leave_snapshot_to_setup();
        else if (snapshot_from_direct) leave_snapshot_direct();
        else                           leave_snapshot_to_active();
        return;
    case UI_SNAPSHOT_EXIT_RUNNING:
        leave_snapshot_direct();
        return;
    default:
        break;
    }
}

/* HOSTLOG 모드 전용 tick.  ui_tick_snapshot 의 구조를 따라가되, modal 분기
 * 는 골격 단계에서 sub-modal 없으니 단순화.  Esc 는 SETUP 으로 한 단계
 * pop (Layer 3 → Layer 2). */
static void ui_tick_hostlog(void)
{
    ui_event_t ev;

    /* Modal 가시성 전이 → cursor focus 전환 (snapshot/screenshot 패턴). */
    {
        BOOLEAN now_modal = ui_modal_is_visible();
        if (now_modal && cursor_focus != CURSOR_FOCUS_MODAL)
            cursor_focus_to_modal();
        else if (!now_modal && cursor_focus == CURSOR_FOCUS_MODAL)
            cursor_focus_restore_from_modal();
    }

    while (input_router_poll_ui_event(&ev)) {
        /* 모달 가시 시 입력 흡수. */
        if (ui_modal_is_visible()) {
            switch (ev.type) {
            case UI_EVENT_KEY:
                ui_modal_handle_key(ev.key.key, ev.key.down);
                break;
            case UI_EVENT_MOUSE_BUTTON:
                if (ev.button.down &&
                    (ev.button.button == 0 || ev.button.button == 1))
                    ui_modal_handle_click(ev.button.button);
                break;
            default: break;
            }
            continue;
        }

        if (ev.type == UI_EVENT_KEY && ev.key.down &&
            !KBD_KEY_IS_E0(ev.key.key) &&
            (UINT8)(ev.key.key & 0xFF) == 0x01 /* Esc */) {
            if (ui_hostlog_handle_escape()) {
                continue;
            }
            kbd_dev_force_release(ev.key.key);
            leave_hostlog_back();
            return;
        }
        if (ev.type == UI_EVENT_KEY) {
            ui_hostlog_handle_key(ev.key.key, ev.key.down);
        } else if (ev.type == UI_EVENT_MOUSE_BUTTON) {
            if (ev.button.down &&
                (ev.button.button == 0 || ev.button.button == 1)) {
                INT32 cx, cy;
                input_router_get_cursor(&cx, &cy);
                BOOLEAN consumed =
                    ui_hostlog_handle_click(cx, cy, ev.button.button);
                if (!consumed) {
                    leave_hostlog_back();
                    return;
                }
            }
        }
    }

    /* Hover — 골격 단계 no-op 이지만 스냅샷 패턴 유지. */
    {
        static INT32   last_cx;
        static INT32   last_cy;
        static BOOLEAN last_valid;
        INT32 cx, cy;
        input_router_get_cursor(&cx, &cy);
        if (!last_valid || cx != last_cx || cy != last_cy) {
            last_cx = cx;
            last_cy = cy;
            last_valid = TRUE;
            if (ui_modal_is_visible())
                ui_modal_handle_hover();
            else
                ui_hostlog_handle_hover(cx, cy);
        }
    }

    ui_hostlog_tick();
    switch (ui_hostlog_consume_exit_request()) {
    case UI_HOSTLOG_EXIT_SETUP:
        leave_hostlog_back();
        return;
    default:
        break;
    }
}

/* EXEC tick — HOSTLOG 와 동일 골격 (Esc → SETUP, key/click 위임). */
static void ui_tick_macroapp(void)
{
    ui_event_t ev;
    {
        BOOLEAN now_modal = ui_modal_is_visible();
        if (now_modal && cursor_focus != CURSOR_FOCUS_MODAL) cursor_focus_to_modal();
        else if (!now_modal && cursor_focus == CURSOR_FOCUS_MODAL) cursor_focus_restore_from_modal();
    }
    while (input_router_poll_ui_event(&ev)) {
        if (ui_modal_is_visible()) {
            if (ev.type == UI_EVENT_KEY) ui_modal_handle_key(ev.key.key, ev.key.down);
            else if (ev.type == UI_EVENT_MOUSE_BUTTON && ev.button.down && (ev.button.button == 0 || ev.button.button == 1))
                ui_modal_handle_click(ev.button.button);
            continue;
        }
        if (ev.type == UI_EVENT_KEY && ev.key.down && !KBD_KEY_IS_E0(ev.key.key) && (UINT8)(ev.key.key & 0xFF) == 0x01) {
            if (ui_macroapp_handle_escape()) continue;
            kbd_dev_force_release(ev.key.key);
            if (macroapp_from_direct) leave_macroapp_direct(); else leave_macroapp_to_setup();
            return;
        }
        if (ev.type == UI_EVENT_KEY) ui_macroapp_handle_key(ev.key.key, ev.key.down, ev.key.shift);
        else if (ev.type == UI_EVENT_MOUSE_BUTTON && ev.button.down) {
            INT32 cx, cy; input_router_get_cursor(&cx, &cy);
            ui_macroapp_handle_click(cx, cy, ev.button.button);
        } else if (ev.type == UI_EVENT_MOUSE_WHEEL) ui_macroapp_handle_wheel(ev.wheel.delta);
    }
    {
        static INT32 last_cx, last_cy; static BOOLEAN last_valid;
        INT32 cx, cy; input_router_get_cursor(&cx, &cy);
        if (!last_valid || cx != last_cx || cy != last_cy) {
            last_cx = cx; last_cy = cy; last_valid = TRUE;
            if (ui_modal_is_visible()) ui_modal_handle_hover(); else ui_macroapp_handle_hover(cx, cy);
        }
    }
    ui_macroapp_tick();
    switch (ui_macroapp_consume_exit_request()) {
    case UI_MACROAPP_EXIT_BACK:
        if (macroapp_from_direct) leave_macroapp_direct(); else leave_macroapp_to_setup();
        return;
    case UI_MACROAPP_EXIT_GUEST:                       /* F9 — Setup closes too */
        if (macroapp_from_direct) leave_macroapp_direct();
        else { ui_macroapp_leave(); ui_state.mode = UI_MODE_SETUP; leave_setup_direct(); }
        return;
    case UI_MACROAPP_EXIT_PICK:                        /* Insert ▶ Image from Screen — on the guest's picture */
        enter_mscreen_from_app();
        return;
    case UI_MACROAPP_EXIT_RECORD:                      /* Insert ▶ Record Input — the guest runs, recorded (§11.14) */
        macro_rec_start();
        if (macroapp_from_direct) leave_macroapp_direct();
        else { ui_macroapp_leave(); ui_state.mode = UI_MODE_SETUP; leave_setup_direct(); }
        serial_print("[ui] recording input — the menu hotkey ends it\n");
        return;
    default: break;
    }
}

static void ui_tick_exec(void)
{
    ui_event_t ev;

    {
        BOOLEAN now_modal = ui_modal_is_visible();
        if (now_modal && cursor_focus != CURSOR_FOCUS_MODAL)
            cursor_focus_to_modal();
        else if (!now_modal && cursor_focus == CURSOR_FOCUS_MODAL)
            cursor_focus_restore_from_modal();
    }

    while (input_router_poll_ui_event(&ev)) {
        if (ui_modal_is_visible()) {
            switch (ev.type) {
            case UI_EVENT_KEY:
                ui_modal_handle_key(ev.key.key, ev.key.down);
                break;
            case UI_EVENT_MOUSE_BUTTON:
                if (ev.button.down &&
                    (ev.button.button == 0 || ev.button.button == 1))
                    ui_modal_handle_click(ev.button.button);
                break;
            default: break;
            }
            continue;
        }

        if (ev.type == UI_EVENT_KEY && ev.key.down &&
            !KBD_KEY_IS_E0(ev.key.key) &&
            (UINT8)(ev.key.key & 0xFF) == 0x01 /* Esc */) {
            if (ui_exec_handle_escape()) {
                continue;
            }
            kbd_dev_force_release(ev.key.key);
            leave_exec_back();
            return;
        }
        if (ev.type == UI_EVENT_KEY) {
            ui_exec_handle_key(ev.key.key, ev.key.down);
        } else if (ev.type == UI_EVENT_MOUSE_BUTTON) {
            if (ev.button.down &&
                (ev.button.button == 0 || ev.button.button == 1)) {
                INT32 cx, cy;
                input_router_get_cursor(&cx, &cy);
                BOOLEAN consumed =
                    ui_exec_handle_click(cx, cy, ev.button.button);
                if (!consumed) {
                    leave_exec_back();
                    return;
                }
            }
        }
    }

    {
        static INT32   last_cx;
        static INT32   last_cy;
        static BOOLEAN last_valid;
        INT32 cx, cy;
        input_router_get_cursor(&cx, &cy);
        if (!last_valid || cx != last_cx || cy != last_cy) {
            last_cx = cx;
            last_cy = cy;
            last_valid = TRUE;
            if (ui_modal_is_visible())
                ui_modal_handle_hover();
            else
                ui_exec_handle_hover(cx, cy);
        }
    }

    ui_exec_tick();
    switch (ui_exec_consume_exit_request()) {
    case UI_EXEC_EXIT_SETUP:
        leave_exec_back();
        return;
    default:
        break;
    }
}

/* MEMVIEW tick — HOSTLOG/EXEC 와 동일 골격. */
static void ui_tick_memview(void)
{
    ui_event_t ev;

    {
        BOOLEAN now_modal = ui_modal_is_visible();
        if (now_modal && cursor_focus != CURSOR_FOCUS_MODAL)
            cursor_focus_to_modal();
        else if (!now_modal && cursor_focus == CURSOR_FOCUS_MODAL)
            cursor_focus_restore_from_modal();
    }

    while (input_router_poll_ui_event(&ev)) {
        if (ui_modal_is_visible()) {
            switch (ev.type) {
            case UI_EVENT_KEY:
                ui_modal_handle_key(ev.key.key, ev.key.down);
                break;
            case UI_EVENT_MOUSE_BUTTON:
                if (ev.button.down &&
                    (ev.button.button == 0 || ev.button.button == 1))
                    ui_modal_handle_click(ev.button.button);
                break;
            default: break;
            }
            continue;
        }

        if (ev.type == UI_EVENT_KEY && ev.key.down &&
            !KBD_KEY_IS_E0(ev.key.key) &&
            (UINT8)(ev.key.key & 0xFF) == 0x01 /* Esc */) {
            if (ui_memview_handle_escape()) {
                continue;
            }
            kbd_dev_force_release(ev.key.key);
            leave_memview_back();
            return;
        }
        if (ev.type == UI_EVENT_KEY) {
            ui_memview_handle_key(ev.key.key, ev.key.down);
        } else if (ev.type == UI_EVENT_MOUSE_BUTTON) {
            if (ev.button.down &&
                (ev.button.button == 0 || ev.button.button == 1)) {
                INT32 cx, cy;
                input_router_get_cursor(&cx, &cy);
                BOOLEAN consumed =
                    ui_memview_handle_click(cx, cy, ev.button.button);
                if (!consumed) {
                    leave_memview_back();
                    return;
                }
            }
        }
    }

    {
        static INT32   last_cx;
        static INT32   last_cy;
        static BOOLEAN last_valid;
        INT32 cx, cy;
        input_router_get_cursor(&cx, &cy);
        if (!last_valid || cx != last_cx || cy != last_cy) {
            last_cx = cx;
            last_cy = cy;
            last_valid = TRUE;
            if (ui_modal_is_visible())
                ui_modal_handle_hover();
            else
                ui_memview_handle_hover(cx, cy);
        }
    }

    ui_memview_tick();
    switch (ui_memview_consume_exit_request()) {
    case UI_MEMVIEW_EXIT_SETUP:
        leave_memview_back();
        return;
    default:
        break;
    }
}

/* ================================================================== */
/* CONSOLE — 키-구동 디버그 콘솔 (Ctrl+Alt+B 직접 진입, DESIGN-DEBUG-PIVOT  */
/* 기둥 2).  Setup 메뉴 경유 Layer3 앱과 달리 RUNNING 에서 직접 진입·게스트   */
/* 정지.                                                                */
/* ================================================================== */
static void leave_console(void)
{
    ui_console_leave();
    if (ui_state.prev_non_active_mode == UI_MODE_RUNNING) {
        ui_state.mode = UI_MODE_RUNNING;
        swallow_overlay_dismiss_keys();
        exit_pause_to_running();
    } else {
        ui_state.mode = UI_MODE_PAUSED_NO_UI;
    }
    sync_pause_label();
    serial_print("[ui] leave CONSOLE\n");
}

void ui_enter_console(void)
{
    if (ui_state.mode == UI_MODE_CONSOLE) return;
    BOOLEAN from_running = (ui_state.mode == UI_MODE_RUNNING);
    if (from_running) {
        ui_state.prev_non_active_mode = UI_MODE_RUNNING;
        enter_pause_from_running();
    } else if (ui_state.mode == UI_MODE_PAUSED_NO_UI) {
        ui_state.prev_non_active_mode = UI_MODE_PAUSED_NO_UI;
    } else {
        return;   /* SETUP/ACTIVE/다른 Layer3 중엔 무시 (증분 1) */
    }
    ui_state.mode = UI_MODE_CONSOLE;
    if (from_running) settle_guest_pause();
    ui_console_enter();
    serial_print("[ui] CONSOLE (Ctrl+Alt+B)\n");
}

static void ui_tick_console(void)
{
    ui_event_t ev;
    while (input_router_poll_ui_event(&ev)) {
        if (ev.type == UI_EVENT_KEY && ev.key.down &&
            !KBD_KEY_IS_E0(ev.key.key) &&
            (UINT8)(ev.key.key & 0xFF) == 0x01 /* Esc */) {
            if (ui_console_handle_escape()) continue;
            kbd_dev_force_release(ev.key.key);
            leave_console();
            return;
        }
        if (ev.type == UI_EVENT_KEY)
            ui_console_handle_key(ev.key.key, ev.key.down);
    }
    ui_console_tick();
    if (ui_console_consume_exit_request()) { leave_console(); return; }
}

/* SCREENSHOT tick — HOSTLOG/EXEC/MEMVIEW 와 동일 골격. */
static void ui_tick_screenshot(void)
{
    ui_event_t ev;

    /* Modal 가시성 전이 → cursor focus 전환 (snapshot 패턴 미러). */
    {
        BOOLEAN now_modal = ui_modal_is_visible();
        if (now_modal && cursor_focus != CURSOR_FOCUS_MODAL)
            cursor_focus_to_modal();
        else if (!now_modal && cursor_focus == CURSOR_FOCUS_MODAL)
            cursor_focus_restore_from_modal();
    }

    while (input_router_poll_ui_event(&ev)) {
        /* 모달 가시 시 입력 흡수 — 갤러리 본체는 보지 못함. */
        if (ui_modal_is_visible()) {
            switch (ev.type) {
            case UI_EVENT_KEY:
                ui_modal_handle_key(ev.key.key, ev.key.down);
                break;
            case UI_EVENT_MOUSE_BUTTON:
                if (ev.button.down &&
                    (ev.button.button == 0 || ev.button.button == 1))
                    ui_modal_handle_click(ev.button.button);
                break;
            default: break;
            }
            continue;
        }

        if (ev.type == UI_EVENT_KEY && ev.key.down &&
            !KBD_KEY_IS_E0(ev.key.key) &&
            (UINT8)(ev.key.key & 0xFF) == 0x01 /* Esc */) {
            if (ui_screenshot_handle_escape()) {
                continue;
            }
            kbd_dev_force_release(ev.key.key);
            if (screenshot_from_direct) leave_screenshot_direct();
            else                        leave_screenshot_to_setup();
            return;
        }
        if (ev.type == UI_EVENT_KEY) {
            ui_screenshot_handle_key(ev.key.key, ev.key.down);
        } else if (ev.type == UI_EVENT_MOUSE_BUTTON) {
            if (ev.button.down &&
                (ev.button.button == 0 || ev.button.button == 1)) {
                INT32 cx, cy;
                input_router_get_cursor(&cx, &cy);
                BOOLEAN consumed =
                    ui_screenshot_handle_click(cx, cy, ev.button.button);
                if (!consumed) {
                    if (screenshot_from_direct) leave_screenshot_direct();
                    else                        leave_screenshot_to_setup();
                    return;
                }
            }
        }
    }

    {
        static INT32   last_cx;
        static INT32   last_cy;
        static BOOLEAN last_valid;
        INT32 cx, cy;
        input_router_get_cursor(&cx, &cy);
        if (!last_valid || cx != last_cx || cy != last_cy) {
            last_cx = cx;
            last_cy = cy;
            last_valid = TRUE;
            if (ui_modal_is_visible())
                ui_modal_handle_hover();
            else
                ui_screenshot_handle_hover(cx, cy);
        }
    }

    ui_screenshot_tick();
    switch (ui_screenshot_consume_exit_request()) {
    case UI_SCREENSHOT_EXIT_SETUP:
        if (screenshot_from_direct) leave_screenshot_direct();
        else                        leave_screenshot_to_setup();
        return;
    default:
        break;
    }
}

static void ui_tick_mscreen(void)
{
    static INT32 lx, ly;
    ui_event_t ev;
    INT32 cx, cy;
    const BOOLEAN modal = ui_modal_is_visible();
    if (modal && cursor_focus != CURSOR_FOCUS_MODAL) cursor_focus_to_modal();
    else if (!modal && cursor_focus == CURSOR_FOCUS_MODAL) cursor_focus_restore_from_modal();

    while (input_router_poll_ui_event(&ev)) {
        if (ui_modal_is_visible()) {
            if (ev.type == UI_EVENT_KEY) ui_modal_handle_key(ev.key.key, ev.key.down);
            else if (ev.type == UI_EVENT_MOUSE_BUTTON && ev.button.down && ev.button.button <= 1) ui_modal_handle_click(ev.button.button);
            continue;
        }
        if (ev.type == UI_EVENT_KEY && ev.key.down) {
            if ((UINT8)(ev.key.key & 0xFF) == 0x01 && !KBD_KEY_IS_E0(ev.key.key)) kbd_dev_force_release(ev.key.key);
            ui_mscreen_key(ev.key.key, ev.key.shift);
        } else if (ev.type == UI_EVENT_MOUSE_BUTTON)
            ui_mscreen_button(ev.button.button, ev.button.down);
    }
    input_router_get_cursor(&cx, &cy);
    if (ui_modal_is_visible() && (cx != lx || cy != ly)) ui_modal_handle_hover();
    lx = cx; ly = cy;
    if (!ui_mscreen_tick()) leave_mscreen_to_app();
}

static void ui_tick_usbdisks(void)
{
    static INT32 lx, ly;
    ui_event_t ev;
    INT32 cx, cy;
    const BOOLEAN modal = ui_modal_is_visible();
    if (modal && cursor_focus != CURSOR_FOCUS_MODAL) cursor_focus_to_modal();
    else if (!modal && cursor_focus == CURSOR_FOCUS_MODAL) cursor_focus_restore_from_modal();

    while (input_router_poll_ui_event(&ev)) {
        const BOOLEAN press = ev.type == UI_EVENT_MOUSE_BUTTON && ev.button.down && ev.button.button <= 1;
        if (ui_modal_is_visible()) {
            if (ev.type == UI_EVENT_KEY) ui_modal_handle_key(ev.key.key, ev.key.down);
            else if (press) ui_modal_handle_click(ev.button.button);
            continue;
        }
        BOOLEAN stay = TRUE;
        if (ev.type == UI_EVENT_KEY && ev.key.down) {
            if (!KBD_KEY_IS_E0(ev.key.key) && (UINT8)(ev.key.key & 0xFF) == 0x01 /* Esc */) {
                kbd_dev_force_release(ev.key.key);
                stay = FALSE;
            } else ui_usbdisks_handle_key(ev.key.key);
        } else if (press) {
            input_router_get_cursor(&cx, &cy);
            stay = ui_usbdisks_handle_click(cx, cy, ev.button.button);
        } else if (ev.type == UI_EVENT_MOUSE_WHEEL)
            ui_usbdisks_handle_wheel(ev.wheel.delta);
        if (!stay) { leave_usbdisks_to_setup(); return; }
    }
    input_router_get_cursor(&cx, &cy);
    if (ui_modal_is_visible() && (cx != lx || cy != ly)) ui_modal_handle_hover();
    lx = cx; ly = cy;
    ui_usbdisks_tick();
}

void ui_tick(void)
{
    ui_event_t ev;

    /* ★임시 (PCI/CMOS 추적): 로그 링이 감기기 전에 세그먼트로 빼고 비운다.
     * 아래 모드 분기들이 각자 early-return 하므로 그 앞에 둔다 — 어느 모드에
     * 있든(콘솔에 들어가 있어도) 흘러나오는 로그를 놓치지 않게. */
    meta_log_autoflush_poll();
    usb_auto_ui_tick();
    com_pass_ui_tick();
    glidept_ui_tick();
    host_disk_hotplug_ui_tick();            /* §usb-live — the volume list follows the disks that came and went */
    vidcap_tick();                          /* §vidcap — before the modes' early returns */
    ui_snapshot_quick_tick();               /* §snap-progress — a posted Quick Save / Load */
    boot_notice_poll();                     /* ui_post_boot_notice */

    if (ui_boot_is_asking()) { ui_tick_boot_ask(); return; }

    if (ui_state.mode == UI_MODE_SNAPSHOT) {
        ui_tick_snapshot();
        return;
    }

    if (ui_state.mode == UI_MODE_HOSTLOG) {
        ui_tick_hostlog();
        return;
    }

    if (ui_state.mode == UI_MODE_EXEC) {
        ui_tick_exec();
        return;
    }

    if (ui_state.mode == UI_MODE_MACROAPP) {
        ui_tick_macroapp();
        return;
    }

    if (ui_state.mode == UI_MODE_MEMVIEW) {
        ui_tick_memview();
        return;
    }

    if (ui_state.mode == UI_MODE_SCREENSHOT) {
        ui_tick_screenshot();
        return;
    }

    if (ui_state.mode == UI_MODE_USBDISKS) {
        ui_tick_usbdisks();
        return;
    }

    if (ui_state.mode == UI_MODE_MSCREEN) {
        ui_tick_mscreen();
        return;
    }

    if (ui_state.mode == UI_MODE_CONSOLE) {
        ui_tick_console();
        return;
    }

    if (ui_state.mode == UI_MODE_MANAGER) {
        while (input_router_poll_ui_event(&ev)) {
            if (ev.type == UI_EVENT_KEY)
                ui_manager_handle_key(ev.key.key, ev.key.down, ev.key.shift);
            else if (ev.type == UI_EVENT_MOUSE_BUTTON)
                ui_manager_handle_button(ev.button.button, ev.button.down);
            else if (ev.type == UI_EVENT_MOUSE_WHEEL)
                ui_manager_handle_wheel(ev.wheel.delta);
        }
        ui_manager_tick();
        return;
    }

    if (ui_state.mode == UI_MODE_SETUP) {
        /* Modal 가시성 전이 — cursor focus 가 MODAL 인지 여부로 비교.
         * static prev 플래그를 안 쓰는 이유: SETUP 세션이 mode 전환으로
         * 갑자기 빠져나가는 경로 (Save/Discard & Exit) 에서 prev 가 stale
         * TRUE 로 누수되어 다음 SETUP 진입 시 잘못된 restore_from_modal
         * 트리거 → focus 가 SETUP 인데 saved_valid 가 이미 클리어된 상태
         * 라 cursor_focus_to_menu 로 폴백 → bounds=MENU(252×176) 인데
         * mode=SETUP 으로 그려져 화면 좌상단에 갇히는 버그. */
        {
            BOOLEAN now_modal = ui_modal_is_visible();
            if (now_modal && cursor_focus != CURSOR_FOCUS_MODAL)
                cursor_focus_to_modal();
            else if (!now_modal && cursor_focus == CURSOR_FOCUS_MODAL)
                cursor_focus_restore_from_modal();
        }

        while (input_router_poll_ui_event(&ev)) {
            /* Modal 이 떠 있으면 모든 입력을 모달이 흡수.  Setup body /
             * popup 어느 쪽도 못 받음. */
            if (ui_modal_is_visible()) {
                switch (ev.type) {
                case UI_EVENT_KEY:
                    ui_modal_handle_key(ev.key.key, ev.key.down);
                    break;
                case UI_EVENT_MOUSE_BUTTON:
                    if (ev.button.down &&
                        (ev.button.button == 0 || ev.button.button == 1))
                        ui_modal_handle_click(ev.button.button);
                    break;
                default: break;
                }
                continue;
            }
            if (ev.type == UI_EVENT_KEY && ev.key.down &&
                !KBD_KEY_IS_E0(ev.key.key) &&
                (UINT8)(ev.key.key & 0xFF) == 0x01 /* Esc */) {
                /* sub-form / popup 이 열려 있으면 ui_setup 이 한 단계 pop
                 * 하고 TRUE.  최상위면 FALSE → ACTIVE 복귀. */
                if (ui_setup_handle_escape()) {
                    continue;
                }
                kbd_dev_force_release(ev.key.key);
                if (setup_from_direct) leave_setup_direct();   /* a hotkey opened it — back to the guest */
                else                   leave_setup_to_active();
                return;
            }
            if (ev.type == UI_EVENT_KEY) {
                ui_setup_handle_key(ev.key.key, ev.key.down);
            } else if (ev.type == UI_EVENT_MOUSE_BUTTON) {
                if (ev.button.down &&
                    (ev.button.button == 0 || ev.button.button == 1)) {
                    INT32 cx, cy;
                    input_router_get_cursor(&cx, &cy);
                    BOOLEAN consumed =
                        ui_setup_handle_click(cx, cy, ev.button.button);
                    if (!consumed) {
                        /* Right-click at root level = leave SETUP. */
                        leave_setup_to_active();
                        return;
                    }
                }
            }
        }

        /* Hover follow — Setup body / popup 또는 modal 버튼 위로 cursor
         * 가 움직였을 때 selection / modal focus 갱신.  cursor 가 움직였
         * 을 때만 (정지 시 키보드 ↑↓ 갱신 덮어쓰지 않게). */
        {
            if (ui_setup_is_media_overlay() && !ui_modal_is_visible()) picker_cursor_clamp();
            static INT32   last_setup_cx;
            static INT32   last_setup_cy;
            static BOOLEAN last_setup_valid;
            INT32 cx, cy;
            input_router_get_cursor(&cx, &cy);
            if (!last_setup_valid || cx != last_setup_cx || cy != last_setup_cy) {
                last_setup_cx = cx;
                last_setup_cy = cy;
                last_setup_valid = TRUE;
                if (ui_modal_is_visible())
                    ui_modal_handle_hover();
                else
                    ui_setup_handle_hover(cx, cy);
            }
        }

        ui_setup_tick();
        switch (ui_setup_consume_exit_request()) {
        case UI_SETUP_EXIT_ACTIVE:
            leave_setup_to_active();
            return;
        case UI_SETUP_EXIT_RUNNING:
            /* Save / Discard 액션 — Layer 1 안 거치고 게스트로 직행. */
            leave_setup_direct();
            return;
        case UI_SETUP_EXIT_HOSTLOG:
            /* Layer 3 Host Log 진입 — Setup state 보존, mode 만 전이.
             * Setup 의 surface 는 즉시 Host Log 에 의해 풀스크린 덮어씀. */
            enter_hostlog_from_setup();
            return;
        case UI_SETUP_EXIT_EXEC:
            enter_exec_from_setup();
            return;
        case UI_SETUP_EXIT_MEMVIEW:
            enter_memview_from_setup();
            return;
        case UI_SETUP_EXIT_SCREENSHOT:
            enter_screenshot_from_setup();
            return;
        case UI_SETUP_EXIT_USBDISKS:
            enter_usbdisks_from_setup();
            return;
        case UI_SETUP_EXIT_MACROAPP:
            enter_macroapp_from_setup();
            return;
        case UI_SETUP_EXIT_SNAPSHOT:
            enter_snapshot_from_setup();
            return;
        default:
            break;
        }
        return;
    }

    /* ACTIVE 가 아니면 큐 비우기만 (탈출 직후 잔여 이벤트 방지).  PAUSED_
     * NO_UI 에서는 router 가 애초에 enqueue 를 안 하지만 안전망으로 비움. */
    if (ui_state.mode != UI_MODE_ACTIVE) {
        while (input_router_poll_ui_event(&ev)) { /* discard */ }
        return;
    }

    /* Modal visibility 전이 감지 — cursor_focus 를 비교 기준으로 (static
     * prev 플래그는 mode 전환 시 누수되어 SETUP 블록에서와 같은 stale-
     * trigger 버그를 일으킴). */
    {
        BOOLEAN now_modal = ui_modal_is_visible();
        if (now_modal && cursor_focus != CURSOR_FOCUS_MODAL)
            cursor_focus_to_modal();
        else if (!now_modal && cursor_focus == CURSOR_FOCUS_MODAL)
            cursor_focus_restore_from_modal();
    }

    while (input_router_poll_ui_event(&ev)) {
        /* 모달이 떠 있으면 입력을 먼저 흡수.  메뉴는 모달 dismiss 후에만
         * 반응. */
        if (ui_modal_is_visible()) {
            switch (ev.type) {
            case UI_EVENT_KEY:
                ui_modal_handle_key(ev.key.key, ev.key.down);
                break;
            case UI_EVENT_MOUSE_BUTTON:
                if (ev.button.down &&
                    (ev.button.button == 0 || ev.button.button == 1))
                    ui_modal_handle_click(ev.button.button);
                break;
            default: break;
            }
            continue;
        }

        switch (ev.type) {
        case UI_EVENT_KEY:
            handle_key(ev.key.key, ev.key.down);
            break;
        case UI_EVENT_MOUSE_BUTTON:
            handle_mouse_button(ev.button.button, ev.button.down);
            break;
        case UI_EVENT_MOUSE_WHEEL:             /* the way to the rows below for a mouse */
            ui_state.selected_index = navigate(ui_state.selected_index, ev.wheel.delta > 0 ? -1 : +1);
            ui_state.dirty = TRUE;
            break;
        default:
            /* MOUSE_MOVE 는 큐를 쓰지 않고 update_hover 로 폴링. */
            break;
        }

        /* item activation 으로 ACTIVE 를 벗어났을 수 있음 */
        if (ui_state.mode != UI_MODE_ACTIVE)
            return;
    }

    /* Hover — 모달이면 모달 버튼 hit-test, 아니면 메뉴 row hit-test.
     * 모달 hover 는 cursor 가 Yes/No 위로 갈 때 focus 따라가도록. */
    if (ui_modal_is_visible())
        ui_modal_handle_hover();
    else
        update_hover();

    if (ui_state.dirty) {
        draw_layer1_menu();
        ui_state.dirty = FALSE;
    }
}

BOOLEAN ui_is_active(void)
{
    return ui_state.mode == UI_MODE_ACTIVE;
}

BOOLEAN ui_is_guest_paused(void)
{
    /* RUNNING 외 모든 모드에서 guest 는 비활성.  BOOT 은 게스트가 아직
     * 시작 안 한 상태로 "pause" 와는 다르지만, 호출처들 (vcpu_run 의
     * VMRUN 게이트, input_router 의 guest drain 게이트) 가 모두 "drain
     * 하지 마라 / VMRUN 타지 마라" 로 동일하게 처리해야 하므로 같이
     * TRUE.  BOOT 에서 vcpu_run 자체가 호출 안 되니 TSC pause 부수효과
     * 도 발생하지 않음. */
    return ui_state.mode != UI_MODE_RUNNING;
}

BOOLEAN ui_consumes_input(void)
{
    return ui_state.mode == UI_MODE_ACTIVE
        || ui_state.mode == UI_MODE_SETUP
        || ui_state.mode == UI_MODE_SNAPSHOT
        || ui_state.mode == UI_MODE_HOSTLOG
        || ui_state.mode == UI_MODE_EXEC
        || ui_state.mode == UI_MODE_MACROAPP
        || ui_state.mode == UI_MODE_MEMVIEW
        || ui_state.mode == UI_MODE_SCREENSHOT
        || ui_state.mode == UI_MODE_USBDISKS
        || ui_state.mode == UI_MODE_MSCREEN
        || ui_state.mode == UI_MODE_CONSOLE
        || ui_state.mode == UI_MODE_MANAGER
        || ui_boot_is_asking()
        || ui_snapshot_quick_busy();        /* §snap-progress — Esc cancels; nothing reaches the guest */
}

ui_mode_t ui_mode(void)
{
    return ui_state.mode;
}

BOOLEAN ui_mode_in_setup_family(void)
{
    switch (ui_state.mode) {
    case UI_MODE_SETUP:
    case UI_MODE_SNAPSHOT:
    case UI_MODE_HOSTLOG:
    case UI_MODE_EXEC:
    case UI_MODE_MACROAPP:
    case UI_MODE_MEMVIEW:
    case UI_MODE_SCREENSHOT:
    case UI_MODE_USBDISKS:
    case UI_MODE_MSCREEN:
        return TRUE;
    default:
        return FALSE;
    }
}

composite_layer_t ui_layer(void)
{
    switch (ui_state.mode) {
    case UI_MODE_ACTIVE:
        return LAYER_OVERLAY;          /* 중앙 메뉴 박스 */
    case UI_MODE_SETUP:
        return ui_setup_is_media_overlay() ? LAYER_OVERLAY : LAYER_HYPERVISOR_ONLY;   /* §picker-overlay */
    case UI_MODE_BOOT:
    case UI_MODE_SNAPSHOT:
    case UI_MODE_HOSTLOG:
    case UI_MODE_EXEC:
    case UI_MODE_MACROAPP:
    case UI_MODE_MEMVIEW:
    case UI_MODE_SCREENSHOT:
    case UI_MODE_USBDISKS:
    case UI_MODE_CONSOLE:
    case UI_MODE_MANAGER:
        return LAYER_HYPERVISOR_ONLY;  /* 풀스크린: BOOT 은 vintage POST,
                                        * SETUP / SNAPSHOT / Layer 3 앱은
                                        * 풀스크린.  guest_surface 비활성. */
    case UI_MODE_MSCREEN:
        return LAYER_GUEST_ONLY;       /* the editor draws its own copy of the picture over it (post-compositor) */
    case UI_MODE_PAUSED_NO_UI:
    case UI_MODE_RUNNING:
    default:
        /* Quick Save/Load progress modal 은 게스트 모드 위 오버레이로
         * 표시 — modal rect 만 hypervisor_surface 에 그려져 LAYER_OVERLAY
         * 로 합성. ACTIVE 메뉴 진입 없이 RUNNING 그대로에서 트리거. */
        if (ui_snapshot_quick_progress_active())
            return LAYER_OVERLAY;
        return LAYER_GUEST_ONLY;
    }
}

/* [PAUSED] 인디케이터를 out (composite) 의 우상단에 그림.
 * - PAUSED_NO_UI : 항상 표시.
 * - ACTIVE       : prev_non_active_mode 가 PAUSED_NO_UI 였으면 표시
 *                  (= 사용자가 이미 pause 상태에서 메뉴를 연 경우).
 *                  RUNNING 에서 메뉴를 연 임시 일시정지에서는 표시 X —
 *                  사용자 의도가 pause 는 아니라서. */
/* §passthrough — presenter 가 «이번 프레임에 이 요소가 그리나» 를 그리기 «전» 에
 * 물어야 한다 (합성 없이 게스트 프레임을 그대로 내보낼지 판정하려면).  다른 세
 * 요소는 state token 이 0 을 돌려줘 그 질문에 답하지만, 이 표시기의 토큰은 모드
 * 자체라 0 이 될 수 없다 — 그래서 조건을 술어로 뽑는다.  draw 함수와 같은 조건을
 * 두 곳에 베끼지 않도록 draw 가 이걸 호출한다. */
BOOLEAN ui_paused_indicator_visible(void)
{
    switch (ui_state.mode) {
    case UI_MODE_PAUSED_NO_UI:
        return TRUE;
    case UI_MODE_ACTIVE:
        return ui_state.prev_non_active_mode == UI_MODE_PAUSED_NO_UI;
    case UI_MODE_SETUP:
        return ui_setup_is_media_overlay() && ui_state.prev_non_active_mode == UI_MODE_PAUSED_NO_UI;
    default:
        return FALSE;
    }
}

rect_t ui_paused_indicator_draw_onto(surface_t *out)
{
    rect_t empty = {0, 0, 0, 0};
    if (!ui_paused_indicator_visible()) return empty;
    if (!out || !out->pixels) return empty;
    if (out->used.w == 0 || out->used.h == 0) return empty;

    UINT32 cols = out->used.w / UI_CELL_W;
    if (cols < PAUSED_TEXT_LEN) return empty;

    UINT32 cx = cols - PAUSED_TEXT_LEN;
    UINT32 cy = 0;
    ui_draw_string(out, cx, cy, PAUSED_TEXT, CGA_YELLOW, CGA_RED);

    rect_t r = { cx * UI_CELL_W, cy * UI_CELL_H,
                 PAUSED_TEXT_LEN * UI_CELL_W, UI_CELL_H };
    return r;
}

/* §vidcap REC indicator — top-left, «REC 3:42» (G since the start: it stops while the guest is
 * paused, like the video).  Host UI: never in the video (DESIGN-VIDEO-CAPTURE §1).  «SAVING» while
 * the encoder drains after a stop.  Not over the Manager / POST (no recording there). */
static BOOLEAN rec_text(char *o, UINTN cap)
{
    if (ui_state.mode == UI_MODE_MANAGER) return FALSE;
    vidcap_state_t st = vidcap_state();
    if (st == VIDCAP_IDLE) return FALSE;
    { const setup_cfg_t *sc = setup_cfg_get(); vcap_cfg_t v;
      if (sc) { setup_cfg_vcap(sc, &v); if (!v.rec_indicator) return FALSE; } }   /* Show REC Indicator (§4.2 resolved) */
    if (st == VIDCAP_FINISHING) { snprintf(o, cap, " SAVING "); return TRUE; }
    UINT64 s = vidcap_elapsed_ms() / 1000;
    if (s >= 3600) snprintf(o, cap, " REC %u:%02u:%02u ", (unsigned)(s / 3600), (unsigned)(s / 60 % 60), (unsigned)(s % 60));
    else           snprintf(o, cap, " REC %u:%02u ", (unsigned)(s / 60), (unsigned)(s % 60));
    return TRUE;
}

/* §11.14 — recording input for the macro editor: «REC INPUT - Ctrl+Alt+Pause ends it», under the video's REC if both */
static BOOLEAN mrec_text(char *o, UINTN cap)
{
    if (!macro_rec_active() || ui_state.mode != UI_MODE_RUNNING) return FALSE;
    char k[48] = "Ctrl+Alt+Pause";
    const setup_cfg_t *sc = setup_cfg_get();
    if (sc) {
        hotkey_binding_t b = setup_cfg_hotkey(sc, HOTKEY_ACTION_OPEN_MENU);
        if (!b.key) b = hotkey_default_binding(HOTKEY_ACTION_OPEN_MENU);
        hotkey_format_display(&b, k, sizeof k);
    }
    snprintf(o, cap, " REC INPUT - %s ends it ", k);
    return TRUE;
}

rect_t ui_rec_indicator_draw_onto(surface_t *out)
{
    rect_t empty = {0, 0, 0, 0};
    char t[24], m[80];
    const BOOLEAN v = rec_text(t, sizeof t), mr = mrec_text(m, sizeof m);
    if (!v && !mr) return empty;
    if (!out || !out->pixels || out->used.w == 0 || out->used.h == 0) return empty;
    UINT32 w = 0, rows = 0;
    if (v) { const UINT32 len = (UINT32)strlen(t); if (out->used.w / UI_CELL_W < len) return empty;
             ui_draw_string(out, 0, 0, t, CGA_WHITE, CGA_RED); w = len; rows = 1; }
    if (mr) { const UINT32 len = (UINT32)strlen(m);
              if (out->used.w / UI_CELL_W >= len) { ui_draw_string(out, 0, rows, m, CGA_WHITE, CGA_RED); if (len > w) w = len; rows++; } }
    rect_t r = { 0, 0, w * UI_CELL_W, rows * UI_CELL_H };
    return r;
}

UINT64 ui_rec_state_token(void)
{
    char t[24], m[80];
    const BOOLEAN v = rec_text(t, sizeof t), mr = mrec_text(m, sizeof m);
    if (!v && !mr) return 0;
    UINT64 h = 1;
    if (v) for (const char *p = t; *p; p++) h = h * 131 + (UINT8)*p;
    if (mr) for (const char *p = m; *p; p++) h = h * 137 + (UINT8)*p;
    return h;
}

rect_t ui_draw_cursor_onto(surface_t *out)
{
    rect_t empty = {0, 0, 0, 0};
    if (ui_state.mode == UI_MODE_MANAGER) {           /* §mgr-mouse — a free-pixel arrow */
        if (!out || !out->pixels) return empty;
        INT32 ox = 0, oy = 0;
        if (out != &hypervisor_surface) {             /* the Manager surface sits centred */
            if (out->used.w > hypervisor_surface.used.w) ox = (INT32)((out->used.w - hypervisor_surface.used.w) / 2);
            if (out->used.h > hypervisor_surface.used.h) oy = (INT32)((out->used.h - hypervisor_surface.used.h) / 2);
        }
        return ui_manager_pointer_onto(out, ox, oy);
    }
    if (ui_state.mode != UI_MODE_ACTIVE &&
        ui_state.mode != UI_MODE_SETUP &&
        ui_state.mode != UI_MODE_SNAPSHOT &&
        ui_state.mode != UI_MODE_HOSTLOG &&
        ui_state.mode != UI_MODE_EXEC &&
        ui_state.mode != UI_MODE_MACROAPP &&
        ui_state.mode != UI_MODE_MEMVIEW &&
        ui_state.mode != UI_MODE_SCREENSHOT &&
        ui_state.mode != UI_MODE_USBDISKS &&
        !(ui_state.mode == UI_MODE_MSCREEN && cursor_focus == CURSOR_FOCUS_MODAL) &&
        !ui_boot_is_asking())
        return empty;
    if (!out || !out->pixels) return empty;

    INT32 cx, cy;
    input_router_get_cursor(&cx, &cy);

    /* cursor 좌표는 현재 focus 의 local 좌표.  visualization origin
     * (composite pixel) 은 focus 별로 다르게 계산. */
    INT32 ox = 0, oy = 0;
    if (cursor_focus == CURSOR_FOCUS_MODAL) {
        UINT32 mox, moy;
        ui_modal_box_origin_px(out, &mox, &moy);
        ox = (INT32)mox;
        oy = (INT32)moy;
    } else if (ui_state.mode == UI_MODE_SETUP && ui_setup_is_media_overlay()) {
        /* §picker-overlay — the box's cells in the 720x400 grid → where the compositor centred it over the guest */
        rect_t u = hypervisor_surface.used;
        if (!u.w || !u.h || out == &hypervisor_surface) return empty;
        ox = (out->used.w > u.w ? (INT32)((out->used.w - u.w) / 2) : 0) - (INT32)u.x;
        oy = (out->used.h > u.h ? (INT32)((out->used.h - u.h) / 2) : 0) - (INT32)u.y;
    } else if (cursor_focus == CURSOR_FOCUS_SETUP ||
               cursor_focus == CURSOR_FOCUS_SNAPSHOT) {
        /* SETUP/SNAPSHOT 좌표계 = composite (= hypervisor full).  composite
         * 와 hypervisor 가 같은 used 라 origin 보정 0.  cursor 좌표 그대로
         * composite 에 박힘. */
        ox = 0;
        oy = 0;
    } else if (out != &hypervisor_surface) {
        /* CURSOR_FOCUS_MENU : hypervisor.used 가 composite 안에 ANCHOR_
         * CENTER 로 평행이동돼 놓이므로 그 오프셋을 더해 메뉴 cell
         * 그리드와 정렬. */
        UINT32 ow = out->used.w;
        UINT32 oh = out->used.h;
        UINT32 hw = hypervisor_surface.used.w;
        UINT32 hh = hypervisor_surface.used.h;
        if (ow > hw) ox = (INT32)((ow - hw) / 2);
        if (oh > hh) oy = (INT32)((oh - hh) / 2);
    }

    /* Cell 경계로 스냅 — 마우스는 픽셀 단위로 부드럽게 움직이지만
     * 커서 시각화는 cell-by-cell 로 점프한다 (Turbo Vision 동작). */
    INT32 cell_x = (cx / (INT32)UI_CELL_W) * (INT32)UI_CELL_W + ox;
    INT32 cell_y = (cy / (INT32)UI_CELL_H) * (INT32)UI_CELL_H + oy;

    for (INT32 ry = 0; ry < (INT32)UI_CELL_H; ry++) {
        INT32 py = cell_y + ry;
        if (py < 0 || py >= (INT32)out->h) continue;
        for (INT32 rx = 0; rx < (INT32)UI_CELL_W; rx++) {
            INT32 px = cell_x + rx;
            if (px < 0 || px >= (INT32)out->w) continue;
            UINT32 *p = &out->pixels[(UINT32)py * out->stride + (UINT32)px];
            *p = (~(*p)) & 0x00FFFFFFu;
        }
    }

    /* 그린 영역 — cell_x/y 가 음수일 수 있어 clamp.  surface_dirty_mark_rect
     * 가 추가 클리핑하므로 over-tight 일 필요는 없음. */
    rect_t r = empty;
    if (cell_x >= 0 && cell_y >= 0 &&
        cell_x < (INT32)out->w && cell_y < (INT32)out->h) {
        r.x = (UINT32)cell_x;
        r.y = (UINT32)cell_y;
        r.w = UI_CELL_W;
        r.h = UI_CELL_H;
    }
    return r;
}

/* §post-overlay-token — see ui_modal_state_token() (ui_modal.c) for why the
 * presenter needs these at all.
 *
 * The cursor is snapped to the cell grid before it is drawn, so the token is
 * the SNAPPED position: sub-cell mouse motion moves no pixel and must not cost
 * a frame.  The focus is in here because the same cursor coordinate draws at a
 * different place depending on which surface owns it (menu / modal / setup). */
UINT64 ui_cursor_state_token(void)
{
    if (ui_state.mode == UI_MODE_MANAGER) return ui_manager_pointer_token();   /* §mgr-mouse */
    if (ui_state.mode != UI_MODE_ACTIVE &&
        ui_state.mode != UI_MODE_SETUP &&
        ui_state.mode != UI_MODE_SNAPSHOT &&
        ui_state.mode != UI_MODE_HOSTLOG &&
        ui_state.mode != UI_MODE_EXEC &&
        ui_state.mode != UI_MODE_MACROAPP &&
        ui_state.mode != UI_MODE_MEMVIEW &&
        ui_state.mode != UI_MODE_SCREENSHOT &&
        ui_state.mode != UI_MODE_USBDISKS &&
        !(ui_state.mode == UI_MODE_MSCREEN && cursor_focus == CURSOR_FOCUS_MODAL) &&
        !ui_boot_is_asking())
        return 0;
    INT32 cx = 0, cy = 0;
    input_router_get_cursor(&cx, &cy);
    UINT64 t = 1;
    t = t * 31 + (UINT64)cursor_focus;
    t = t * 31 + (UINT64)(UINT32)(cx / (INT32)UI_CELL_W);
    t = t * 31 + (UINT64)(UINT32)(cy / (INT32)UI_CELL_H);
    return t;
}

/* §post-overlay-token — the [PAUSED] indicator's visibility is derived from the
 * UI mode, so the mode IS its state. */
UINT64 ui_paused_state_token(void)
{
    return (UINT64)ui_state.mode + 1;
}
