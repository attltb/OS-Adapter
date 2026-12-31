/*
 * input_router.c — See input_router.h for design.
 *
 * Single subscriber to kbd_dev/mouse_dev notifies.  Runs hotkey
 * detection on the just-updated kbd_dev bitmap, then dispatches
 * either to the hypervisor UI (when active) or the guest i8042
 * drain (when inactive).
 *
 * Every chord is a bindable action detected on the rising edge — the
 * menu's Ctrl+Alt+Pause too, fixed until 2026-11-18 (user: install default,
 * rebindable).  Pause is a PS/2 self-releasing key (no hardware break
 * byte) — kbd_dev sets and immediately clears the bit when the E1 burst
 * arrives, which still gives us the single rising edge we need.
 */

#include <stdlib.h>            /* getenv · strtoull — HOTKEY_GRACE_MS */
#include <stdio.h>
#include "config/host_cfg.h"   /* §host-vol */
#include "ui/ui_setup.h"   /* ui_setup_hotkey_apply */
#include "tools/macro.h"   /* §mac-hotkey */
#include "ui/ui_toast.h"   /* Fast Forward hotkey feedback */
#include "driver/input_router.h"
#include "driver/kbd_dev.h"
#include "driver/mouse_dev.h"
#include "driver/early_del.h"
#include "driver/hotkey.h"
#include "guest/kbd/i8042.h"
#include "ui/ui_switcher.h"
#include "ui/ui.h"
#include "ui/ui_snapshot.h"
#include "config/setup_cfg.h"
#include "tools/serial.h"
#include "tools/snapshot.h"     /* snapshot_device_ops_t — router state save */
#include "tools/tsc.h"
#include "tools/debug/checkpoint.h"  /* checkpoint_break — debug hotkey path */
#include "tools/debug/config.h"      /* DEBUG_MODE gate */
#include "fs/meta.h"                 /* meta_log_flush — Ctrl+Alt+L post-mortem dump */
#include "guest/debug/freeze.h"      /* debug_freeze_request — Ctrl+Alt+A full bundle */
#include "tools/timer.h"             /* timer_register_bsp — §quit-chord */

#define UI_EVENT_QUEUE_SIZE  32

static struct {
    /* ui_active 는 여기 복사본을 들지 않는다 — 단일 출처는 ui.c.
     * ui_is_active() 로 조회.  공유는 check_hotkeys / 분기 판단에만
     * 사용되므로 race 걱정 없음. */
    void (*guest_kbd_drain)(void);
    void (*guest_mouse_service)(void);
    BOOLEAN prev_logdump_chord; /* edge-detect for Ctrl+Alt+L (host-log dump) */

    /* User-binding hotkey 의 chord 별 prev 상태.  setup_cfg.hotkeys 에
     * 등록된 action 전부를 setup_cfg 인덱스 순서대로 추적 (HOTKEY_ACTION_*).
     * 동일 chord 가 여러 action 에 동시 할당되는 일은 hotkey UI 의 swap
     * 정책으로 차단되니, action 별 독립 edge 검출이 안전. */
    BOOLEAN prev_user_chord[HOTKEY_ACTION_COUNT];

    /* UI event queue (ring buffer).  Producer = on_kbd_dev_key_event
     * and on_mouse_dev_update (button transitions).  Consumer = UI via
     * input_router_poll_ui_event. */
    ui_event_t ev_buf[UI_EVENT_QUEUE_SIZE];
    UINT8      ev_head;
    UINT8      ev_tail;
    UINT8      ev_count;
    UINT32     ev_dropped;   /* lifetime overflow counter, serial-logged */

    /* Cursor state (absolute, hypervisor_surface coord space).  Updated
     * from on_mouse_dev_update while ACTIVE.  cursor_w/h = clamp bounds. */
    INT32  cursor_x;
    INT32  cursor_y;
    UINT32 cursor_w;
    UINT32 cursor_h;
    UINT8  prev_buttons;

    /* UI key auto-repeat.  PS/2 typematic 풍 — 키 하나를 일정 시간 (초기
     * delay) 동안 누르면 그 이후 일정 간격으로 synthetic down 이벤트가
     * UI 큐로 들어감.  Modifier 키는 제외.  repeat_key=0 이면 추적 없음. */
    UINT16 repeat_key;
    UINT64 repeat_next_tsc;    /* absolute TSC at which to fire next repeat */
} router;

/* PS/2 typematic 기본값 비슷하게.  초기 delay 500 ms, 이후 ~30 Hz. */
#define UI_REPEAT_INITIAL_US   500000ULL
#define UI_REPEAT_INTERVAL_US  33000ULL

/* ================================================================== */
/* UI event queue helpers                                              */
/* ================================================================== */

static void ui_event_push(const ui_event_t *ev)
{
    if (router.ev_count >= UI_EVENT_QUEUE_SIZE) {
        router.ev_dropped++;
        /* Rate-limit the log: print only on first drop and every 32nd
         * after that, so a stuck consumer doesn't flood serial. */
        if (router.ev_dropped == 1 || (router.ev_dropped & 0x1F) == 0)
            serial_printf("[input-router] UI event queue overflow (dropped=%u)\n",
                          router.ev_dropped);
        return;
    }
    router.ev_buf[router.ev_tail] = *ev;
    router.ev_tail = (router.ev_tail + 1) % UI_EVENT_QUEUE_SIZE;
    router.ev_count++;
}

/* ================================================================== */
/* UI key auto-repeat                                                  */
/* ================================================================== */
/*
 * PS/2 typematic 풍.  실제 키보드가 알아서 해주는 동작이지만 우리 UI 는
 * source 가 USB HID / UEFI ConIn / virtio 등 여러 갈래라 일관성 위해
 * 여기서 직접 합성.  Modifier 키 (Shift/Ctrl/Alt/lock 류) 는 제외.
 */

static BOOLEAN key_should_repeat(UINT16 key)
{
    if (key == KBD_KEY_PAUSE) return FALSE;
    UINT8 sc = KBD_KEY_CODE(key);
    if (!KBD_KEY_IS_E0(key)) {
        switch (sc) {
        case 0x2A: case 0x36:                /* L/R Shift */
        case 0x1D:                           /* L Ctrl */
        case 0x38:                           /* L Alt */
        case 0x3A:                           /* CapsLock */
        case 0x45:                           /* NumLock */
        case 0x46:                           /* ScrollLock */
            return FALSE;
        }
    } else {
        switch (sc) {
        case 0x1D:                           /* R Ctrl */
        case 0x38:                           /* R Alt / AltGr */
            return FALSE;
        }
    }
    return TRUE;
}

static void repeat_arm(UINT16 key)
{
    router.repeat_key      = key;
    router.repeat_next_tsc = tsc_rdtsc() + UI_REPEAT_INITIAL_US * tsc_per_us;
}

static void repeat_clear_if(UINT16 key)
{
    if (router.repeat_key == key)
        router.repeat_key = 0;
}

/* poll 직전에 호출되어 시간 됐으면 synthetic down 을 큐에 push.  bitmap
 * 이 비었으면 (force_release 등) 자동 abort. */
static void repeat_pump(void)
{
    if (router.repeat_key == 0) return;
    if (!ui_consumes_input()) {
        router.repeat_key = 0;
        return;
    }
    if (!kbd_dev_is_pressed(router.repeat_key)) {
        router.repeat_key = 0;
        return;
    }
    UINT64 now = tsc_rdtsc();
    if (now < router.repeat_next_tsc) return;

    ui_event_t ev = {
        .type = UI_EVENT_KEY,
        .key  = { .key = router.repeat_key, .down = TRUE,
                  .shift = kbd_dev_is_pressed(0x2A) || kbd_dev_is_pressed(0x36) },
    };
    ui_event_push(&ev);
    router.repeat_next_tsc = now + UI_REPEAT_INTERVAL_US * tsc_per_us;
}

/* ================================================================== */
/* UI event poll                                                       */
/* ================================================================== */

BOOLEAN input_router_poll_ui_event(ui_event_t *out)
{
    repeat_pump();
    if (router.ev_count == 0)
        return FALSE;
    *out = router.ev_buf[router.ev_head];
    router.ev_head = (router.ev_head + 1) % UI_EVENT_QUEUE_SIZE;
    router.ev_count--;
    return TRUE;
}

/* ================================================================== */
/* Hotkey detection                                                    */
/* ================================================================== */

static BOOLEAN ctrl_held(void)
{
    return kbd_dev_is_pressed(0x1D) ||             /* L Ctrl */
           kbd_dev_is_pressed(KBD_KEY_E0(0x1D));   /* R Ctrl */
}

static BOOLEAN alt_held(void)
{
    return kbd_dev_is_pressed(0x38) ||             /* L Alt */
           kbd_dev_is_pressed(KBD_KEY_E0(0x38));   /* R Alt */
}

/* Returns TRUE if a hotkey chord fired in this notify — caller must
 * drop any pending kbd_dev bytes (they are the chord that triggered
 * the toggle, not input for guest/UI).
 *
 * 첫 호출에서는 prev_*_chord 를 *현재 chord 값* 으로 init 만 하고 fire
 * skip — 부팅 직후 modifier / key 가 stuck 으로 이미 set 된 상태면
 * BSS-zero 인 prev_*_chord 와의 비교에서 false rising edge 가 잡혀
 * 자동 trigger 되는 것을 차단. */
void host_power_off(void);
static void quit_chord_fire(void *arg, UINT64 sched)   /* §quit-chord — on the vCPU */
{
    (void)arg; (void)sched;
    host_power_off();                  /* does not return */
}

/* §mouse-capture · §kbd-grab (host/sdl_fb.c) — the window backend takes it on its own thread.  No window (DRM
 * appliance): nothing to release. */
__attribute__((weak)) void fb_request_mouse_release(void) {}
__attribute__((weak)) void fb_request_fullscreen(void) {}

/* §host-vol — the volume hotkeys and the keyboard's own volume keys (host/evdev.c): +1 / -1 a step, 0 = mute. */
void input_router_volume_key(int dir)
{
    if (!host_vol_ours()) return;
    if (dir) host_vol_step(dir * HOST_VOL_STEP);
    else     host_vol_mute_toggle();
    BOOLEAN muted;
    const UINT8 v = host_vol_get(&muted);
    ui_volbar_show(v, muted);
}

/* The host keyboard's autorepeat (host/evdev.c), key = ours, 0 = a volume key (dir says which): a held volume chord
 * keeps stepping, ten a second — the repeat itself is ~30, the whole range in half a second.  Every other hotkey
 * fires once a press, and the guest makes its own repeats. */
static UINT16 g_vol_key;             /* the arrow of the volume chord that fired last … */
static UINT8  g_vol_mods;            /* … its modifiers … */
static int    g_vol_dir;             /* … and its direction; 0 = none */
static UINT64 g_vol_t;
void input_router_key_repeat(UINT16 key, int dir)
{
    if (key) {
        if (!g_vol_dir || key != g_vol_key) return;
        const UINT8 held = (ctrl_held() ? HOTKEY_MOD_CTRL : 0) | (alt_held() ? HOTKEY_MOD_ALT : 0);
        if ((g_vol_mods & (HOTKEY_MOD_CTRL | HOTKEY_MOD_ALT)) != held || ui_setup_hotkey_capturing()) { g_vol_dir = 0; return; }
        dir = g_vol_dir;
    }
    const UINT64 now = tsc_rdtsc();
    if (g_vol_t && tsc_to_us(now - g_vol_t) < 100000) return;
    g_vol_t = now;
    input_router_volume_key(dir);
}

/* The bound action's work. */
static void run_action(UINT32 i, const setup_cfg_t *cfg)
{
    (void)cfg;
    switch ((hotkey_action_t)i) {
    case HOTKEY_ACTION_OPEN_MENU:    ui_toggle();                        break;
    case HOTKEY_ACTION_OPEN_SETUP:   ui_request_setup_open();            break;
    case HOTKEY_ACTION_OPEN_CONSOLE: ui_enter_console();                 break;
    case HOTKEY_ACTION_PAUSE:        ui_request_pause_toggle();          break;
#if DEBUG_MODE >= 1
    /* Debug builds only (2026-11-18 user): power-off loses the guest's
     * unsaved work — too big a risk for a product hotkey. */
    case HOTKEY_ACTION_POWER_OFF: {
        /* §quit-chord (2026-11-01 user) — the guest soft-off path
         * (host_power_off: VT back to text, then exit), done on the vCPU
         * like the host power button; this notify may run on the input
         * thread.  Was the fixed Ctrl+Alt+End; now its default binding. */
        static int quit_timer = -1;
        if (quit_timer < 0) {
            serial_print("[input-router] hotkey: power off\n");
            quit_timer = timer_register_bsp(quit_chord_fire, NULL, 1);
        }
        break;
    }
#endif
    case HOTKEY_ACTION_MOUSE_RELEASE: fb_request_mouse_release();       break;
    case HOTKEY_ACTION_MACRO_STOP:   macro_kill_toggle();               break;   /* DESIGN-MACRO §7 */
    case HOTKEY_ACTION_FULLSCREEN:   fb_request_fullscreen();           break;
    case HOTKEY_ACTION_SWITCHER:     ui_switcher_toggle();              break;
    case HOTKEY_ACTION_VOL_UP:       input_router_volume_key(1);        break;
    case HOTKEY_ACTION_VOL_DOWN:     input_router_volume_key(-1);       break;
    case HOTKEY_ACTION_VOL_MUTE:     input_router_volume_key(0);        break;
    case HOTKEY_ACTION_MENU_PERF:    ui_request_quick_menu(UI_QMENU_PERF);    break;
    case HOTKEY_ACTION_MENU_DISPLAY: ui_request_quick_menu(UI_QMENU_DISPLAY); break;
    case HOTKEY_ACTION_MENU_MEDIA:   ui_request_quick_menu(UI_QMENU_MEDIA);   break;
    case HOTKEY_ACTION_SNAPSHOT_MGR: ui_request_snapshot_open();         break;
    case HOTKEY_ACTION_QUICK_SAVE:   ui_request_quick_save();            break;
    case HOTKEY_ACTION_QUICK_LOAD:   ui_request_quick_load();            break;
    case HOTKEY_ACTION_TAKE_SHOT:    ui_request_screenshot_capture();    break;
    case HOTKEY_ACTION_OPEN_GALLERY: ui_request_screenshot_gallery_open(); break;
    case HOTKEY_ACTION_VIDEO_CAPTURE: ui_request_video_capture_toggle(); break;
    case HOTKEY_ACTION_OPEN_VIDEO_FOLDER: ui_request_video_folder_open(); break;
    case HOTKEY_ACTION_OPEN_HOSTLOG: ui_request_inspect(0);              break;
    case HOTKEY_ACTION_MACRO_APP:    ui_request_macroapp();              break;
    case HOTKEY_ACTION_OPEN_EXEC:    ui_request_inspect(1);              break;
    case HOTKEY_ACTION_OPEN_MEMVIEW: ui_request_inspect(2);              break;
    case HOTKEY_ACTION_FAST_FORWARD:
    case HOTKEY_ACTION_FF_X1: case HOTKEY_ACTION_FF_X2:
    case HOTKEY_ACTION_FF_X4: case HOTKEY_ACTION_FF_X8: {   /* DESIGN-SETUP-LAYOUT.md §3.6 — the vCPU applies it at its next pace point */
        extern int jit_ff_set(UINT32 n);
        extern UINT32 jit_ff_get(void);
        UINT32 want = i == HOTKEY_ACTION_FF_X1 ? 1u : i == HOTKEY_ACTION_FF_X2 ? 2u
                    : i == HOTKEY_ACTION_FF_X4 ? 4u : i == HOTKEY_ACTION_FF_X8 ? 8u
                    : jit_ff_get() > 1u ? 1u : (cfg->ff_rate ? cfg->ff_rate : 4u);
        int r = jit_ff_set(want);
        serial_printf("[input-router] fast forward → %d\n", (INT64)r);
        ui_toast_show(r < 0 ? "Fast Forward: not with this pacer mode"
                    : r == 2 ? "Fast Forward x2" : r == 4 ? "Fast Forward x4"
                    : r == 8 ? "Fast Forward x8" : "Fast Forward off");
        break;
    }
    case HOTKEY_ACTION_MEDIA_CD1: case HOTKEY_ACTION_MEDIA_CD2: case HOTKEY_ACTION_MEDIA_CD3:
    case HOTKEY_ACTION_MEDIA_CD4: case HOTKEY_ACTION_MEDIA_FDA: case HOTKEY_ACTION_MEDIA_FDB:
        ui_request_media_picker((UINT8)(i - HOTKEY_ACTION_MEDIA_CD1));
        break;
    default: {                       /* display · CPU Speed · eject — a Setup value */
        const char *msg = ui_setup_hotkey_apply(i);
        if (msg) ui_toast_show(msg);
        break;
    }
    }
}

/* §hk-hostui (2026-12-01 user) — actions that belong to the host, not the guest: they fire in every mode
 * (Setup and the other host screens included), and their trigger key never reaches the host UI as typing.
 * Everything else stays guest-only (RUNNING / PAUSED_NO_UI).  Release Mouse is the case that made this a
 * rule: Setup is where the mouse is needed back, and it was the one place the chord did nothing.
 * While Setup is capturing a chord none of them fires — the chord must reach the capture to be rebound. */
static BOOLEAN hotkey_is_host_level(UINT32 i)
{
    return i == HOTKEY_ACTION_OPEN_MENU || i == HOTKEY_ACTION_MOUSE_RELEASE || i == HOTKEY_ACTION_FULLSCREEN
        || i == HOTKEY_ACTION_SWITCHER || i == HOTKEY_ACTION_VOL_UP || i == HOTKEY_ACTION_VOL_DOWN || i == HOTKEY_ACTION_VOL_MUTE;
}

static BOOLEAN check_hotkeys(void)
{
    BOOLEAN ctrl = ctrl_held();
    BOOLEAN alt  = alt_held();
    BOOLEAN fired = FALSE;
    static BOOLEAN first_check = TRUE;


#if DEBUG_MODE >= 1
    /* Ctrl+Alt+L — flush the serial log ring to /HOSTLOG.TXT on the META FAT,
     * readable from any host OS afterward (the post-mortem path meta_log_flush
     * documents).  Bare-metal post-mortem aid when there is no serial port; gated
     * behind DEBUG_MODE like the Ctrl+Alt+B break, so it is inactive in the
     * production `make usb` build.  Read-only w.r.t. guest state.  L's scan code
     * = 0x26; suppress it from the guest like the other chords. */
    BOOLEAN logdump_chord = kbd_dev_is_pressed(0x26) && ctrl && alt;
    if (logdump_chord && !router.prev_logdump_chord) {
        kbd_dev_force_release(0x26);
        EFI_STATUS ls = meta_log_flush();
        if (ls == EFI_SUCCESS)
            serial_print("[input-router] hotkey: Ctrl+Alt+L — host log flushed to /HOSTLOG.TXT\n");
        else
            serial_printf("[input-router] hotkey: Ctrl+Alt+L — log flush FAILED (0x%lx; META mounted?)\n",
                          (UINT64)ls);
        fired = TRUE;
    }
    router.prev_logdump_chord = logdump_chord;

    /* Ctrl+Alt+A — request the full freeze-analysis bundle (diag files +
     * consistent guest snapshot), serviced by the BSP at the run-loop top.
     * freeze=FALSE: dump and keep running.  A's scan code = 0x1E. */
    static BOOLEAN s_prev_audiodiag_chord;
    BOOLEAN audiodiag_chord = kbd_dev_is_pressed(0x1E) && ctrl && alt;
    if (audiodiag_chord && !s_prev_audiodiag_chord) {
        kbd_dev_force_release(0x1E);
        debug_freeze_request("manual Ctrl+Alt+A", FALSE);
        serial_print("[input-router] hotkey: Ctrl+Alt+A — requested full bundle (diag + snapshot) from BSP\n");
        fired = TRUE;
    }
    s_prev_audiodiag_chord = audiodiag_chord;
#endif

    /* User-binding hotkey dispatch — setup_cfg.hotkeys[] 의 5 action 을
     * 순회.  각 binding 의 (mods, key) 가 현재 held 상태와 정확히 일치
     * 하는 rising edge 에서 해당 action handler 호출.
     *
     * Dispatch 게이트 (호스트 수준 동작 — 메뉴 · Release Mouse — 은 예외, §hk-hostui): 현재 mode 가 RUNNING / PAUSED_NO_UI 일 때만 fire
     * — 모든 action 이 게스트가 활성 중일 때만 의미 있고, host UI 활성
     * 중 (특히 hotkey 편집 모달 안) fire 되면 사용자가 의도하지 않은
     * 모드 전이/스냅샷 트리거가 일어남.  단 chord 의 prev 추적은 mode
     * 무관하게 항상 갱신 — 안 하면 host UI 안에서 chord 가 held 인 채
     * RUNNING 복귀 시 spurious rising edge 가 잡혀 발동.                 */
    const setup_cfg_t *cfg = setup_cfg_get();
    if (cfg) {
        ui_mode_t mode = ui_mode();
        BOOLEAN dispatch_user = (mode == UI_MODE_RUNNING ||
                                 mode == UI_MODE_PAUSED_NO_UI);

        UINT8 cur_mods = 0;
        if (ctrl)                                cur_mods |= HOTKEY_MOD_CTRL;
        if (alt)                                 cur_mods |= HOTKEY_MOD_ALT;
        if (kbd_dev_is_pressed(0x2A) ||
            kbd_dev_is_pressed(0x36))            cur_mods |= HOTKEY_MOD_SHIFT;

        /* §hk-grace (2026-11-27 user) — many keyboards cannot carry Ctrl+Alt+<key>: the key matrix
         * drops one of the three, and the host reports «Ctrl up» (or «Alt up») just before the key
         * goes down (KEYLOG on the user's keyboard: Ctrl+Alt+M arrived as Ctrl↓ Alt↓ Ctrl↑ M↓ most
         * times, with ghost K and «,» besides).  Which three keys fail is per keyboard and cannot be
         * predicted, so the default chords cannot dodge it — a modifier let go within the grace
         * (HOTKEY_GRACE_MS, default 80) still counts, as long as the other one is still held.
         * Both gone (the user typing Alt+M right after a chord is the false hit this guards) = no. */
        UINT64 now = tsc_rdtsc();
        static BOOLEAN s_pc, s_pa;
        static UINT64  s_ctrl_up, s_alt_up;
        static UINT64  s_grace_us = ~0ull;
        if (s_grace_us == ~0ull) {
            const char *e = getenv("HOTKEY_GRACE_MS"); s_grace_us = (e && *e ? strtoull(e, NULL, 0) : 80) * 1000u;
        }
        if (s_pc && !ctrl) s_ctrl_up = now;
        if (s_pa && !alt)  s_alt_up  = now;
        s_pc = ctrl; s_pa = alt;
        UINT8 grace_mods = 0;
        if (!ctrl && s_ctrl_up && tsc_to_us(now - s_ctrl_up) <= s_grace_us) grace_mods |= HOTKEY_MOD_CTRL;
        if (!alt  && s_alt_up  && tsc_to_us(now - s_alt_up)  <= s_grace_us) grace_mods |= HOTKEY_MOD_ALT;

        /* §11.14 — recording input (the macro editor's Insert ▶ Record Input): a host app mode where the guest runs.
         * The host-level hotkeys work as in every host screen; the menu hotkey ends the recording (its default chord
         * if it is unbound — there must be a way out); the guest's hotkeys do nothing and are left out of it. */
        const BOOLEAN rec = g_macro_rec_on && mode == UI_MODE_RUNNING;
        for (UINT32 i = 0; i < HOTKEY_ACTION_COUNT; i++) {
            if (!hotkey_available((hotkey_action_t)i)) continue;
            hotkey_binding_t hb = setup_cfg_hotkey(cfg, (hotkey_action_t)i);   /* (auto) → the user's (§4.2) */
            if (rec && i == HOTKEY_ACTION_OPEN_MENU && !hb.key) hb = hotkey_default_binding(HOTKEY_ACTION_OPEN_MENU);
            const hotkey_binding_t *b = &hb;
            if (ui_switcher_active() && i != HOTKEY_ACTION_SWITCHER && (i < HOTKEY_ACTION_VOL_UP || i > HOTKEY_ACTION_VOL_MUTE)) {
                router.prev_user_chord[i] = b->key && kbd_dev_is_pressed(b->key);      /* §multi — not while the switcher is up */
                continue;
            }
            /* Just given this key (Manager ▶ Settings): the press that gave it is not the first use of it. */
            static hotkey_binding_t s_had[HOTKEY_ACTION_COUNT];
            if (!hotkey_same(&s_had[i], b)) { s_had[i] = *b; router.prev_user_chord[i] = b->key && kbd_dev_is_pressed(b->key); }
            /* Unbound (key==0) 은 항상 false — prev 도 false 로 안정.    */
            BOOLEAN keyd  = (b->key != 0) && kbd_dev_is_pressed(b->key);
            BOOLEAN chord = keyd && b->mods == cur_mods;
            UINT8   graced = 0;
            if (keyd && !chord && grace_mods
                && !(b->mods & ~(cur_mods | grace_mods))                       /* every bound modifier held or just let go */
                && !(cur_mods & ~b->mods)                                      /* nothing extra held */
                && (b->mods & cur_mods & (HOTKEY_MOD_CTRL | HOTKEY_MOD_ALT))) {   /* one of Ctrl / Alt still down */
                chord = TRUE; graced = b->mods & grace_mods;
            }
            /* The menu works in every mode (ui_toggle: open it, close it, leave Setup
             * and the other host screens) — except while Setup is capturing a chord,
             * where the menu's own chord must reach the capture to be rebound. */
            BOOLEAN gate = hotkey_is_host_level(i) ? !ui_setup_hotkey_capturing()   /* §hk-hostui */
                                                   : dispatch_user;
            if (rec && chord && !router.prev_user_chord[i] && !hotkey_is_host_level(i)) {   /* a guest hotkey: nothing */
                if (b->key != KBD_KEY_PAUSE) kbd_dev_force_release(b->key);
                macro_rec_hotkey_taken(b->key);
                serial_printf("[input-router] hotkey action=%u ignored — recording input\n", i);
                fired = TRUE;
                router.prev_user_chord[i] = chord;
                continue;
            }
            if (chord && !router.prev_user_chord[i] && gate) {
                /* chord trigger key 가 guest 로 새지 않도록 bitmap 에서
                 * 제거.  Pause 는 PS/2 가
                 * 자기-release 라 skip. */
                if (b->key != KBD_KEY_PAUSE)
                    kbd_dev_force_release(b->key);

                if (graced)
                    serial_printf("[input-router] hotkey action=%u (mods=%02x key=%04x) — §hk-grace: %a let go %lu µs before\n",
                                  i, b->mods, b->key,
                                  (UINT64)(UINTN)(graced == (HOTKEY_MOD_CTRL | HOTKEY_MOD_ALT) ? "Ctrl+Alt"
                                                  : (graced & HOTKEY_MOD_CTRL) ? "Ctrl" : "Alt"),
                                  tsc_to_us(now - ((graced & HOTKEY_MOD_CTRL) ? s_ctrl_up : s_alt_up)));
                else
                    serial_printf("[input-router] hotkey action=%u (mods=%02x key=%04x)\n",
                                  i, b->mods, b->key);

                g_vol_dir = i == HOTKEY_ACTION_VOL_UP ? 1 : i == HOTKEY_ACTION_VOL_DOWN ? -1 : 0;
                g_vol_key = b->key; g_vol_mods = b->mods;
                if (rec && i == HOTKEY_ACTION_OPEN_MENU) {                          /* §11.14 — back to the editor */
                    macro_rec_hotkey_taken(b->key);                                 /* its chord is not the recording's */
                    ui_request_record_end();
                }
                else run_action(i, cfg);
                fired = TRUE;
            }
            router.prev_user_chord[i] = chord;
        }
        /* §mac-hotkey — the rules' own hotkey("…") chords (tools/macro.c), on the same gate as the guest
         * hotkeys; the key is taken out of the guest's view the same way. */
        if (dispatch_user && !ui_switcher_active() && !ui_setup_hotkey_capturing()) {
            UINT16 rk = 0;
            if (macro_hotkey_poll(cur_mods, fired, kbd_dev_is_pressed, &rk)) {
                if (rk && rk != KBD_KEY_PAUSE) kbd_dev_force_release(rk);
                serial_printf("[input-router] macro hotkey (mods=%02x key=%04x)\n", cur_mods, rk);
                fired = TRUE;
            }
        }
    }

    if (first_check) {
        first_check = FALSE;
        return FALSE;
    }
    return fired;
}

/* ================================================================== */
/* Notify handlers                                                     */
/* §in-sink — the USB keyboards / mice (guest/usb/usb_hid.c) are served next to the
 * i8042, each from its own sink queue; kept outside the snapshotted router block. */
static void (*g_usb_kbd_service)(void);
static void (*g_usb_mouse_service)(void);

/* ================================================================== */

static void on_kbd_dev_update(void)
{
    BOOLEAN hotkey_fired = check_hotkeys();

    /* 토글 프레임은 guest 로도 UI 로도 흘러가지 않음.  ui_toggle() 이
     * 이미 enter 시엔 OBF flush + held-key break 주입, exit 시엔 make
     * 주입으로 게스트 상태 정리를 끝낸 뒤라, 이 notify 에서 같이 도착
     * 한 chord 바이트를 drain 하면 그게 전부 중복/오염이 된다. */
    if (hotkey_fired || ui_switcher_active()) {
        kbd_dev_clear_scancode_queue();
        return;
    }

    /* §snap-progress — a Quick Save / Load holds the machine (device lock) while the mode stays
     * RUNNING: draining into the guest keyboard here would block this thread behind it, and the
     * Esc meant to cancel it would only arrive after the save (measured 2026-11-22). */
    if (kbd_dev_guest_blocked())
        return;

    if (ui_is_guest_paused()) {
        /* ACTIVE 또는 PAUSED_NO_UI — guest 는 tsc 동결 상태라 drain 하면
         * 안 됨.  sc_queue 는 RUNNING 복귀 시 ui_exit_pause 가 일괄 clear.
         * UI 경로는 kbd_dev_set_key_event_cb 쪽으로 따로 들어간다. */
        return;
    }

    if (router.guest_kbd_drain)
        router.guest_kbd_drain();
    if (g_usb_kbd_service)
        g_usb_kbd_service();
}

/* High-level key event from kbd_dev.  Fires after the scancode notify
 * so hotkey detection in on_kbd_dev_update has already run and ui_active
 * reflects the post-hotkey state.  Only enqueues while UI is active;
 * guest path is served by the scancode notify.
 *
 * The menu chord's key is filtered out while its modifiers are held — it
 * belongs to the hypervisor and must not show up as UI navigation input
 * (Pause, unbound, means nothing to the UI either).  Setup's hotkey capture
 * sees everything, so the menu chord can be rebound. */
static void on_kbd_dev_key_event(UINT16 key, BOOLEAN down)
{
    if (ui_switcher_active()) {                             /* §multi — the switcher's; chords are hotkeys, not its keys */
        if (!(ctrl_held() && alt_held())) ui_switcher_key(key, down);
        return;
    }
    /* Boot phase DEL latch (early_del).  vmm_main's boot path checks it
     * to decide whether to enter pre-VM Setup.  Editing-block Delete is
     * E0 0x53; numpad "." with NumLock off is 0x53.  Both should trigger
     * Setup entry as Award/AMI did.  */
    if (down && ui_mode() == UI_MODE_BOOT &&
        (key == KBD_KEY_E0(0x53) || key == 0x53))
        early_del_set();

    /* UI 가 입력을 먹는 모드 (ACTIVE = Layer 1, SETUP = Layer 2) 에서만
     * enqueue. */
    if (!ui_consumes_input())
        return;

    if (!ui_setup_hotkey_capturing()) {
        if (key == KBD_KEY_PAUSE)
            return;
        const setup_cfg_t *mc = setup_cfg_get();
        for (UINT32 a = 0; mc && a < HOTKEY_ACTION_COUNT; a++) {
            if (!hotkey_is_host_level(a)) continue;
            const hotkey_binding_t mb = setup_cfg_hotkey(mc, (hotkey_action_t)a);
            if (mb.key && key == mb.key &&
                (!(mb.mods & HOTKEY_MOD_CTRL) || ctrl_held()) &&
                (!(mb.mods & HOTKEY_MOD_ALT)  || alt_held()))
                return;
        }
    }

    /* The debug-console chord's trigger key belongs to the hotkey, not the console
     * line.  Filter only in the console and only while its modifiers are held, so a
     * plain typed 'b' (the console `bp` command) still arrives — and Setup's hotkey
     * capture still sees the chord, so it can be rebound. */
    if (ui_mode() == UI_MODE_CONSOLE) {
        const setup_cfg_t *cfg = setup_cfg_get();
        const hotkey_binding_t cbv = setup_cfg_hotkey(cfg, HOTKEY_ACTION_OPEN_CONSOLE);
        const hotkey_binding_t *cb = cfg ? &cbv : NULL;
        if (cb && cb->key && key == cb->key &&
            (!(cb->mods & HOTKEY_MOD_CTRL) || ctrl_held()) &&
            (!(cb->mods & HOTKEY_MOD_ALT)  || alt_held()))
            return;
    }

    /* Auto-repeat 추적 — 새 키 down 이 들어오면 그 키로 갱신 (이전 키
     * repeat 는 자동 취소), up 이 들어오면 추적 중인 키와 일치할 때만 해제. */
    if (down) {
        if (key_should_repeat(key)) repeat_arm(key);
    } else {
        repeat_clear_if(key);
    }

    ui_event_t ev = {
        .type = UI_EVENT_KEY,
        .key  = { .key = key, .down = down,
                  .shift = kbd_dev_is_pressed(0x2A) || kbd_dev_is_pressed(0x36) },
    };
    ui_event_push(&ev);
}

static INT32 clamp_i32(INT32 v, INT32 lo, INT32 hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* §multi — the switcher opens over a guest that runs on: what it believes is held is let go of (as after a host screen). */
void input_router_leave_guest(void)
{
    if (ui_is_guest_paused() || ui_mode() == UI_MODE_BOOT) return;
    kbd_dev_clear_scancode_queue();
    kbd_dev_emit_all_breaks(i8042_inject_kbd_byte);
    i8042_raise_kbd_irq_now();
    input_router_guest_release_held();
    mouse_dev_clear();
    mouse_dev_report(0, 0, 0, 0);
    if (router.guest_mouse_service) router.guest_mouse_service();
}

static void on_mouse_dev_update(void)
{
    if (ui_switcher_active()) {
        INT16 x, y;
        INT8  z;
        UINT8 b;
        if (mouse_dev_get_deltas(&x, &y, &z, &b)) ui_switcher_mouse(x, y, z, b);
        return;
    }
    if (!ui_is_guest_paused()) {
        if (router.guest_mouse_service)
            router.guest_mouse_service();
        if (g_usb_mouse_service)
            g_usb_mouse_service();
        return;
    }

    if (ui_mode() != UI_MODE_ACTIVE &&
        ui_mode() != UI_MODE_SETUP &&
        ui_mode() != UI_MODE_SNAPSHOT &&
        ui_mode() != UI_MODE_HOSTLOG &&
        ui_mode() != UI_MODE_EXEC &&
        ui_mode() != UI_MODE_MACROAPP &&
        ui_mode() != UI_MODE_MEMVIEW &&
        ui_mode() != UI_MODE_SCREENSHOT &&
        ui_mode() != UI_MODE_USBDISKS &&
        ui_mode() != UI_MODE_MSCREEN &&
        ui_mode() != UI_MODE_MANAGER &&
        !ui_boot_is_asking()) {
        /* PAUSED_NO_UI — guest 정지 중이므로 drain 안 함.  delta 는 mouse_dev
         * 가 자체 상한(2048) 까지만 누적하고 그 이후 drop, ui_exit_pause 에서
         * mouse_dev_clear() 로 전체 정리. */
        return;
    }

    /* ACTIVE / SETUP / SNAPSHOT / Layer 3 / MANAGER: delta 를 consumer 로 퍼와 abs
     * cursor 에 적분.  버튼 전이는 UI 이벤트 큐로. */
    INT16 dx, dy;
    INT8  dz;
    UINT8 buttons;
    if (!mouse_dev_get_deltas(&dx, &dy, &dz, &buttons))
        return;

    if (router.cursor_w > 0 && router.cursor_h > 0) {
        /* mouse_dev delivers the host backends' HID-convention deltas (+X=right,
         * +Y=down) — the SAME as the hypervisor_surface cursor space — so integrate
         * both directly, no flip.  The guest's PS/2 (+Y=up) sign flip lives in the
         * i8042 aux path, not here (see d3444bc).  The old code flipped Y here on the
         * stale assumption that mouse_dev was PS/2-convention, which inverted the
         * host UI cursor vertically. */
        router.cursor_x = clamp_i32(router.cursor_x + dx,
                                    0, (INT32)router.cursor_w - 1);
        router.cursor_y = clamp_i32(router.cursor_y + dy,
                                    0, (INT32)router.cursor_h - 1);
    }

    /* 버튼 변화만 enqueue.  3 비트 (L/R/M) 각 비트의 rising/falling 을
     * 독립 이벤트로. */
    UINT8 changed = buttons ^ router.prev_buttons;
    for (UINT8 bit = 0; bit < 3; bit++) {
        UINT8 mask = (UINT8)(1 << bit);
        if (!(changed & mask)) continue;
        BOOLEAN down = (buttons & mask) != 0;
        ui_event_t ev = {
            .type   = UI_EVENT_MOUSE_BUTTON,
            .button = { .button = bit, .down = down },
        };
        ui_event_push(&ev);
    }
    router.prev_buttons = buttons;
    /* The wheel: one event per report (§mgr-mouse — the Manager scrolls with it;
     * the other UI ticks ignore the type). */
    if (dz) {
        ui_event_t ev = { .type = UI_EVENT_MOUSE_WHEEL, .wheel = { .delta = dz } };
        ui_event_push(&ev);
    }
}

/* ================================================================== */
/* Public API                                                          */
/* ================================================================== */

void input_router_init(void)
{
    router.guest_kbd_drain     = NULL;
    router.guest_mouse_service = NULL;

    router.ev_head    = 0;
    router.ev_tail    = 0;
    router.ev_count   = 0;
    router.ev_dropped = 0;

    router.cursor_x     = 0;
    router.cursor_y     = 0;
    router.cursor_w     = 0;
    router.cursor_h     = 0;
    router.prev_buttons = 0;

    router.repeat_key      = 0;
    router.repeat_next_tsc = 0;

    kbd_dev_set_notify(on_kbd_dev_update);
    kbd_dev_set_key_event_cb(on_kbd_dev_key_event);
    mouse_dev_set_notify(on_mouse_dev_update);

    extern snapshot_device_ops_t input_router_snap_ops;
    snapshot_register(&input_router_snap_ops);
}

/* ================================================================== */
/* Snapshot support                                                    */
/*                                                                     */
/* The router struct holds both serializable state (chord edge flags,  */
/* event ring, cursor) and two function pointers (guest_kbd_drain /    */
/* mouse_service) wired by input_router_set_guest_drains at boot.      */
/* The pointers are stable across same-session save/load — round-trip */
/* via raw memcpy works.  Cross-session reload (different binary load  */
/* address) would invalidate them; on that path the post-restore boot  */
/* would re-call set_guest_drains anyway, so the saved values get      */
/* overwritten.  Same trade-off as smm.saved_hpa / opl3.chip pointers. */
/* ================================================================== */

static UINT32 input_router_snap_size_fn(void) { return (UINT32)sizeof(router); }

/* NULL-and-rebind for host fn pointers — VMM 베이스가 매 부팅마다
 * 다르므로 절대 주소로 저장하면 cross-boot load 시 stale.  save 는
 * fn pointer 자리에 NULL 마스킹, load 는 현 부팅의 호스트 init 이
 * input_router_set_guest_drains 로 박아둔 값 보존.  설계 = docs/
 * DESIGN-SNAPSHOT-CORRECTNESS.md (host pointer 저장 금지). */
static void input_router_snap_save(void *buf)
{
    __typeof__(router) tmp = router;
    tmp.guest_kbd_drain     = NULL;
    tmp.guest_mouse_service = NULL;
    *(__typeof__(router) *)buf = tmp;
}

static EFI_STATUS input_router_snap_load(const void *buf, UINT32 size)
{
    /* ★Everything in here is host-UI transient (chord edges, the UI event ring,
     * cursor, key repeat) — none of it is guest state.  Its size follows
     * HOTKEY_ACTION_COUNT, so adding a hotkey action changed it and made every
     * older snapshot fail to load (b207d1a7 → «irouter load failed», found
     * 11-18).  A block of another size is dropped, not refused: the edges are
     * re-armed as on a fresh boot and the ring starts empty. */
    if (size != sizeof(router)) {
        serial_printf("[SNAP] irouter: block %u B != %u B (other build) — transient UI state reset\n",
                      size, (UINT32)sizeof(router));
        for (UINT32 i = 0; i < HOTKEY_ACTION_COUNT; i++) router.prev_user_chord[i] = TRUE;
        router.ev_head = router.ev_tail = router.ev_count = 0;
        router.repeat_key = 0;
        return EFI_SUCCESS;
    }
    void (*saved_kbd)(void)   = router.guest_kbd_drain;
    void (*saved_mouse)(void) = router.guest_mouse_service;
    router = *(const __typeof__(router) *)buf;
    router.guest_kbd_drain     = saved_kbd;
    router.guest_mouse_service = saved_mouse;
    return EFI_SUCCESS;
}

snapshot_device_ops_t input_router_snap_ops = {
    .name        = "irouter",
    .magic       = 0x52545049U,    /* 'IPTR' */
    .version     = 1,
    .size        = input_router_snap_size_fn,
    .fingerprint = NULL,
    .save        = input_router_snap_save,
    .load        = input_router_snap_load,
};

void input_router_set_guest_drains(void (*kbd_drain)(void),
                                   void (*mouse_service)(void))
{
    router.guest_kbd_drain     = kbd_drain;
    router.guest_mouse_service = mouse_service;
}

void input_router_set_guest_usb_input(void (*kbd)(void), void (*mouse)(void))
{
    g_usb_kbd_service = kbd; g_usb_mouse_service = mouse;
}

static void (*g_guest_release_held)(void);
void input_router_set_guest_release_held(void (*release)(void)) { g_guest_release_held = release; }
void input_router_guest_release_held(void) { if (g_guest_release_held) g_guest_release_held(); }


void input_router_get_cursor(INT32 *x, INT32 *y)
{
    if (x) *x = router.cursor_x;
    if (y) *y = router.cursor_y;
}

void input_router_set_cursor(INT32 x, INT32 y)
{
    if (router.cursor_w == 0 || router.cursor_h == 0) {
        router.cursor_x = 0;
        router.cursor_y = 0;
        return;
    }
    router.cursor_x = clamp_i32(x, 0, (INT32)router.cursor_w - 1);
    router.cursor_y = clamp_i32(y, 0, (INT32)router.cursor_h - 1);
}

void input_router_set_cursor_bounds(UINT32 w, UINT32 h)
{
    router.cursor_w = w;
    router.cursor_h = h;
    /* 이미 찍혀 있는 값을 새 바운드에 맞게 재clamp */
    input_router_set_cursor(router.cursor_x, router.cursor_y);
}

BOOLEAN input_router_button_held(UINT8 button)
{
    if (button >= 3) return FALSE;
    return (router.prev_buttons & (UINT8)(1u << button)) != 0;
}
