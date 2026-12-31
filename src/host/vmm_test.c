/*
 * src/host/vmm_test.c — dev-box driver for the Linux VMM entry,
 * phase-4 increment 4.2: SeaBIOS bring-up.
 *
 * src/vmm_main.c is the real Linux entry (int main + boot orchestration).  This
 * harness supplies the three weak boot seams (vmm.h) plus the link-only stubs
 * for run-loop/device deps not pulled into this target.  No main(), no vcpu —
 * vmm_main owns both.
 *
 *   vmm_guest_entry()          -> the architectural reset vector F000:FFF0
 *   vmm_load_guest()           -> bios_init(): copy + map the SeaBIOS ROM
 *   vmm_register_host_sources()-> PIT timerfd (IRQ0) + a watchdog
 *
 * SeaBIOS's POST trace (CONFIG_DEBUG_IO -> outb 0x402) is serviced by the real
 * guest_debug_port and lands in serial_putc_src(), which this harness prints to
 * stdout.  Seeing the "SeaBIOS" banner on 0x402 proves the firmware POSTs on the
 * Linux VMM entry.  A SIGALRM watchdog bounds the run (SeaBIOS without a boot
 * device loops rather than exiting).
 *
 * Build & run:  make run-vmm
 */
#define _GNU_SOURCE
#include "render/guest_view.h"
#include "guest/vga/vga_card1.h"
#include <stdio.h>
#include "guest/chipset/shadow.h"   /* shadow_recapture_rom_backing */
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <signal.h>
#include <pthread.h>
#include <errno.h>
#include <time.h>
#include <stdint.h>
#include <sys/timerfd.h>
#include <sys/stat.h>

#include "vm.h"
#include "vmm.h"
#include "host/event.h"
#include "guest/ioport.h"
#include "guest/mmio.h"
#include "guest/pic/pic.h"
#include "guest/kbd/i8042.h"     /* i8042_ring_dump — freeze-state capture */
#include "guest/pci/pci_emu.h"
#include "guest/bios/init.h"
#include "ui/ui.h"               /* ui_mode / ui_is_guest_paused — UI selftest */
#include "tools/debug/debug_printf.h"   /* DBG_CLS_KWEDGE */
#include "driver/kbd_dev.h"      /* kbd_dev_key_down/up — synthesize the hotkey chord */
#include "driver/mouse_dev.h"    /* mouse_dev_report — synthesize a headless mouse click */
#include "render/render_ctx.h"   /* hypervisor_surface — Layer-1 menu pixel audit */
#include "render/logscreen.h"
#include "render/present.h"      /* present_output_is_published_guest — §passthrough */
#include "guest/vga/vga_device.h" /* vga_device_render_count — mode-set frame dump */
#include "guest/vga/vga_trace.h"  /* vgatrace / note directives */
#include "tools/serial.h"        /* serial_print / serial_log_get — Host Log ring check */
#include "fs/volume.h"        /* picker backend selftest (fs_volume over fs_posix) */
#include "guest/machine.h"       /* machine_get — the host bridge the sanity check expects */
#include "tools/snapshot.h"      /* snapshot engine round-trip selfcheck */
#include "tools/tsc.h"           /* tsc_pause_begin/end — freeze guest-virtual time across a save */
#include "tools/screenshot.h"    /* screenshot capture engine round-trip selfcheck */
#include "guest/vga/render.h"    /* vga_renddbg_dump — §renddbg at the capture */
#include "tools/png.h"           /* png_decode_rgb — read the captured PNG back */
#include "fs/meta.h"             /* meta_open/size/read — read the captured file back */
#include "guest/usb/usb_ports.h"
#include "tools/host_disk.h"     /* host_disk_t — mark the install-volume disk as ours */
#include "guest/sound/opl3.h"    /* opl3_write — drive the SB16/OPL3 tone selfcheck */
#include "guest/sound/pcspk.h"   /* pcspk_pit_ch2_* / port61 — drive the PC speaker selfcheck */
#include "host/net.h"/* host_net_tx/poll — drive the SLIRP net selfcheck */
#include "guest/pci/piix4_acpi.h"/* piix4_acpi_pwrbtn_press — power-button forward test */
#include "guest/cpu/x86/jit/jit_engine.h"        /* jit_set_test_mode/markverify — headless TESTCPU oracle arm */
#include "guest/debug/guest_debug_port.h" /* dbg_set_testcpu_cfg — TESTCPU run-mode word */

/* tsc_per_us / tsc_pause_* are owned by tools/tsc.c (linked REAL now); the PIT
 * tick comes from the real pit.c via the timerfd-driven timer wheel
 * (tools/timer.c + timer_timerfd.c), not a faked timerfd here. */

/* ===================== serial / debug-port observability ================== */
/* The SeaBIOS POST trace (debugcon 0x402) and our own serial_print() both feed
 * here; print to stdout and watch for two markers so the watchdog can report a
 * verdict: the "SeaBIOS" banner (POST started) and "PCI: init" (POST reached
 * PCI enumeration — only happens in the 32-bit POST that executes from the high
 * ROM alias, so it's the marker specific to the high-alias mapping). */
static volatile sig_atomic_t g_saw_seabios = 0;
static volatile sig_atomic_t g_saw_pci_init = 0;
static volatile sig_atomic_t g_saw_boot = 0;       /* POST complete -> boot-device search */
static volatile sig_atomic_t g_saw_bootjump = 0;   /* SeaBIOS jumped to a boot sector — device unknown */
static volatile sig_atomic_t g_disk_attached = 0;  /* a host block device was registered */

/* Wheel probe: a HOST-clock timer registered on the real wheel.  It fires only
 * if the timerfd-driven wheel is being serviced during the vmm's active guest
 * execution (host_poll_events between vmexits, §2.4) — a growing count proves
 * the timer-layer integration, where BDA 0040:006C does not (FreeDOS owns INT08h
 * post-boot).  Runs on a worker thread (HOST-clock = AP-eligible). */
static volatile UINT64 g_probe_ticks;
static void probe_tick(void *a, UINT64 sched) { (void)sched; (void)a; g_probe_ticks++; }
/* ★프로토타입을 손으로 베끼지 않는다 — 베낀 것은 조용히 썩는다.  실제로 썩었다:
 * timer_func_t 가 `sched` 인자를 받도록 바뀌었는데(DESIGN-GUEST-TIMER §1.4) 이
 * 지역 선언 때문에 이 파일만 경고 없이 옛 시그니처로 통과하고 있었다. */
#include "tools/timer.h"
#include "guest/debug/blkring.h"   /* §anomaly-dump — 정지 감시 콜백 */

/* Host input backend (host/sdl_input.c / host/evdev.c): setup + headless
 * self-test (backend-neutral names; evdev's selftest is a no-op). */
void host_input_register(void);
void host_input_selftest_type(const char *s);

/* ================================================================== */
/* DBG_CLASSES=KWEDGE — «게스트는 도는데 키가 안 읽힌다» 를 잡는다.     */
/*                                                                     */
/* i8042 출력 버퍼에 스캔코드가 ~3 초 안 읽힌 채 남아 있으면 PIC·i8042 링을  */
/* 덤프하고 계속 돈다(풀리면 한 줄 더).  「키가 박혔다 / 입력이 안 먹는다」  */
/* 류의 서명이다 — 게스트 블록은 계속 돌기 때문에 §anomaly-dump(블록 계수    */
/* 정지)로는 안 보인다.  완전 정지는 그쪽이 본다.                          */
/* ★UI 로 게스트가 서 있는 동안은 재지 않는다 — 셋업을 열어 둔 채 키가 쌓이면 */
/*   정상인데 막힘으로 읽힌다(blkring_wedge_tick 과 같은 게이트).           */
/* ================================================================== */
#if DEBUG_MODE >= 1
static void *kbd_wedge_watch_thread(void *a)
{
    (void)a;
    sleep(5);
    int kbd_stuck = 0, kbd_reported = 0;
    for (;;) {
        usleep(250000);
        if (!debug_class_is_on(DBG_CLS_KWEDGE) || ui_is_guest_paused()) {
            kbd_stuck = 0; kbd_reported = 0; continue;
        }
        if (i8042_has_data()) {
            if (++kbd_stuck == 12 && !kbd_reported) {    /* ~3 s OBF never drained */
                serial_printf("[kbd-wedge] *** i8042 INPUT PIPE WEDGED — a scancode unread ~3s "
                              "while guest runs (irq1(KBD)_masked=%d, pic_has_pending=%d) ***\n",
                              (INT64)pic_irq_masked(1), (INT64)pic_has_pending());
                i8042_ring_dump();
                { UINT8 ps[6]; pic_debug_state(ps);
                  serial_printf("[pic] master IRR=%x ISR=%x IMR=%x | slave IRR=%x ISR=%x IMR=%x\n",
                                (UINT64)ps[0], (UINT64)ps[1], (UINT64)ps[2],
                                (UINT64)ps[3], (UINT64)ps[4], (UINT64)ps[5]); }
                pic_irq_ring_dump();
                kbd_reported = 1;
            }
        } else {
            if (kbd_reported)
                serial_printf("[kbd-wedge] i8042 output drained again (was a transient stall)\n");
            kbd_stuck = 0; kbd_reported = 0;
        }
    }
    return NULL;
}
#endif

/* SELFTEST=input[:<secs>]: after the guest has booted to the prompt, type a
 * command via synthesized SDL key events (same path as a real keystroke) so the
 * input pipeline can be verified headlessly — the typed chars + output land on
 * the VGA screen (guest_surface).  Fires once. */
static void selftest_tick(void *a, UINT64 sched)
{
    (void)sched;
    (void)a;
    static int done = 0;
    if (done) return;
    done = 1;
    printf("[selftest] typing \"dir\\r\" into the guest\n");
    fflush(stdout);
    host_input_selftest_type("dir\r");
}

static void selftest_dump(const char *name);   /* §selftest dump= */

/* SELFTEST=ui[:<secs>]: after the guest has booted (mode RUNNING), synthesize
 * the Ctrl+Alt+Pause hotkey chord through kbd_dev — the SAME path a real keystroke
 * takes (kbd_dev -> input_router on_kbd_dev_update -> check_hotkeys -> ui_toggle)
 * — and confirm the hypervisor UI activates (mode -> ACTIVE, guest paused via
 * TSC freeze, Layer-1 menu drawn onto hypervisor_surface).  Headless proof that
 * the UI core (UI-campaign increment 1) is live, not just linked.  Fires once;
 * leaves the UI ACTIVE (the run then ends on the watchdog / KVM_RUN_SECS).
 * With `dump=<prefix>` in SELFTEST, hypervisor_surface goes to <prefix>ui.ppm. */
static UINT64 hyp_surface_nonzero(void)
{
    if (!hypervisor_surface.pixels) return 0;
    UINT32 w = hypervisor_surface.used.w ? hypervisor_surface.used.w : hypervisor_surface.w;
    UINT32 h = hypervisor_surface.used.h ? hypervisor_surface.used.h : hypervisor_surface.h;
    UINT64 n = 0;
    for (UINT32 y = 0; y < h; y++)
        for (UINT32 x = 0; x < w; x++)
            if (hypervisor_surface.pixels[(UINT64)y * hypervisor_surface.stride + x] & 0xFFFFFF) n++;
    return n;
}

/* SHOT_PATH=<path.ppm>: on SIGUSR1, dump composite_surface (the final shown
 * frame, guest+UI) to <path> as a P6 PPM.  prun's `shot` sends SIGUSR1 then
 * converts PPM→PNG host-side.  This raw dump is the dev-box (prun) graphics
 * observation channel — it sidesteps the flaky in-VMM PNG path
 * (screenshot_capture) and needs no QMP (which only the appliance/qrun has).
 * ★A tiny tear is possible (read while the compositor writes) — this dump runs on
 * its own 100 ms worker and takes no lock, so a shot can land mid-compose and show
 * a horizontal band that **was never on screen**.  That is not theoretical: on
 * 2026-08-17 it made me report a guest-side tearing regression that the user could
 * not see on the actual display (DESIGN-GUEST-TIMER §1.4.4).
 *
 * `SHOT_SRC=published` captures `guest_present_current()` instead — the
 * PUBLISHED guest frame, which is a complete frame by construction (render_ctx.c
 * advances the published index only after the copy). Tear-free, but guest-only
 * (no UI overlay).  ★**Use it whenever the question is "did the GUEST tear".**
 * `SHOT_SRC=both` adds the second card's frame beside the usual one (<path>.c1).
 * The default stays composite_surface so existing uses are unchanged. */
static volatile sig_atomic_t g_shot_req;
static const char *g_shot_path;
static void shot_sig(int s) { (void)s; g_shot_req = 1; }
/* §dual-head — the second card's published frame, to SHOT_PATH (`SHOT_SRC=c1`) or beside it as <SHOT_PATH>.c1 (`both`). */
static void shot_dump_c1(int beside)
{
    extern surface_t c1_guest_present_current(void);
    extern void      c1_guest_present_release(void);
    if (!vga_card_dual()) return;
    surface_t pub = c1_guest_present_current();
    if (pub.pixels && pub.used.w && pub.used.h) {
        UINT32 w = pub.used.w, h = pub.used.h;
        char out[600], tmp[620];
        snprintf(out, sizeof out, "%s%s", g_shot_path, beside ? ".c1" : "");
        snprintf(tmp, sizeof tmp, "%s.tmp", out);
        FILE *f = fopen(tmp, "wb");
        if (f) {
            fprintf(f, "P6\n%u %u\n255\n", w, h);
            for (UINT32 y = 0; y < h; y++)
                for (UINT32 x = 0; x < w; x++) {
                    UINT32 c = pub.pixels[(size_t)(pub.used.y + y) * pub.stride + (pub.used.x + x)];
                    unsigned char rgb[3] = { (c >> 16) & 0xff, (c >> 8) & 0xff, c & 0xff };
                    fwrite(rgb, 1, 3, f);
                }
            fclose(f);
            rename(tmp, out);
            printf("[shot] video card 2 → %s (%ux%u)\n", out, w, h);
            fflush(stdout);
        }
    }
    c1_guest_present_release();
}
static void shot_dump_tick(void *a, UINT64 sched)
{
    (void)sched;
    (void)a;
    if (!g_shot_req || !g_shot_path) return;
    g_shot_req = 0;
    static int src_pub = -1, src_c1 = 0, src_both = 0;
    if (src_pub < 0) {
        const char *e = getenv("SHOT_SRC");
        src_pub = (e && e[0] == 'p') ? 1 : 0;
        src_c1  = (e && e[0] == 'c' && e[1] == '1');   /* §dual-head — the second card's published frame */
        src_both = (e && e[0] == 'b');                  /* the usual shot + the second card's beside it */
        if (src_pub) printf("[shot] source = published guest frame (tear-free)\n");
        if (src_c1)  printf("[shot] source = video card 2 (c1) published frame\n");
    }
    surface_t pub;
    surface_t *s = &composite_surface;
    if (src_both || src_c1) shot_dump_c1(src_both);
    if (src_c1) return;
    /* §passthrough — 합성을 건너뛴 프레임에서는 composite_surface 가 낡았다.
     * 그때는 노브와 무관하게 게시 버퍼가 «화면에 있는 것» 이다.
     * ★static src_pub 을 덮어쓰면 안 된다 — 한 번 passthrough 를 본 뒤로 UI 가
     * 떠도 계속 게스트만 찍게 된다.  판정은 이 호출에서만 유효한 지역값으로. */
    int use_pub = src_pub || present_output_is_published_guest();
    if (!src_pub && logscreen_surface()) { s = logscreen_surface(); use_pub = 0; }   /* the debug console is open */
    if (use_pub) { pub = gv_present_current(); s = &pub; }   /* §dual-head — the shown card's frame */
    if (!s->pixels) { if (use_pub) gv_present_release(); return; }
    UINT32 w = s->used.w ? s->used.w : s->w;
    UINT32 h = s->used.h ? s->used.h : s->h;
    UINT32 ox = s->used.w ? s->used.x : 0, oy = s->used.h ? s->used.y : 0;
    if (!w || !h) { if (use_pub) gv_present_release(); return; }
    char tmp[600]; snprintf(tmp, sizeof tmp, "%s.tmp", g_shot_path);
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        printf("[shot] open %s failed\n", tmp); fflush(stdout);
        if (use_pub) gv_present_release();
        return;
    }
    fprintf(f, "P6\n%u %u\n255\n", w, h);
    for (UINT32 y = 0; y < h; y++)
        for (UINT32 x = 0; x < w; x++) {
            UINT32 c = s->pixels[(size_t)(oy + y) * s->stride + (ox + x)];
            unsigned char rgb[3] = { (c >> 16) & 0xff, (c >> 8) & 0xff, c & 0xff };
            fwrite(rgb, 1, 3, f);
        }
    fclose(f);
    rename(tmp, g_shot_path);    /* atomic publish — prun waits for mtime change */
    printf("[shot] composite → %s (%ux%u)\n", g_shot_path, w, h);
    /* §renddbg says the numbers belong to whoever CAPTURED the frame, and a
     * screenshot is a capture.  It was hooked only into the unit tester, so an
     * APP run — the only way to reach a Windows desktop — could not say which
     * scan-out arm drew the image it just saved.  No-op unless RENDDBG. */
    vga_renddbg_dump("shot");
    fflush(stdout);
    /* §swap — 빌린 게시 슬롯 반납 (render_ctx.h). */
    if (use_pub) gv_present_release();
}

/* MODESET_DUMP=<prefix>: whenever the guest raster changes shape, dump the
 * next few rendered frames to <prefix>NNN.ppm.
 *
 * For catching the garbage frame reported on every mode switch.  A mode change
 * lasts one or two render periods, which is far too short to hit with prun's
 * on-demand `shot`, and reasoning about it from CRCs has already proved to be
 * a good way to reach a confident wrong answer -- so trip on the geometry
 * change and keep the frames.
 *
 * Deliberately host-side and polling: it samples guest_surface without any
 * cooperation from vga_render, so the render path and its dirty/fence
 * discipline are untouched.  The cost is that a dumped frame may be torn if
 * the sample lands mid-render, which for this diagnostic is information
 * rather than noise.  Dev-only; does nothing unless the env var is set.
 */
static const char *g_mdump_prefix;
static UINT32 g_mdump_left, g_mdump_seq, g_mdump_last_rc;
static UINT32 g_mdump_last_w, g_mdump_last_h;

static void modeset_dump_tick(void *a, UINT64 sched)
{
    (void)sched;
    (void)a;
    if (!g_mdump_prefix) return;
    surface_t *s = &guest_surface;
    if (!s->pixels) return;

    UINT32 w = s->used.w, h = s->used.h;
    if (!w || !h) return;

    if (w != g_mdump_last_w || h != g_mdump_last_h) {
        g_mdump_last_w = w;
        g_mdump_last_h = h;
        g_mdump_left = 6;              /* the transition frame plus five after */
        printf("[mdump] geometry -> %ux%u, capturing %u frames\n",
               w, h, g_mdump_left);
        fflush(stdout);
    }
    if (!g_mdump_left) return;

    /* One dump per actually-rendered frame, not per poll. */
    UINT32 rc = vga_device_render_count();
    if (rc == g_mdump_last_rc) return;
    g_mdump_last_rc = rc;
    g_mdump_left--;

    char path[600];
    snprintf(path, sizeof path, "%s%03u.ppm", g_mdump_prefix, g_mdump_seq++);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%u %u\n255\n", w, h);
    for (UINT32 y = 0; y < h; y++)
        for (UINT32 x = 0; x < w; x++) {
            UINT32 c = s->pixels[(size_t)(s->used.y + y) * s->stride + (s->used.x + x)];
            unsigned char rgb[3] = { (c >> 16) & 0xff, (c >> 8) & 0xff, c & 0xff };
            fwrite(rgb, 1, 3, f);
        }
    fclose(f);
    printf("[mdump] %s (%ux%u, render #%u)\n", path, w, h, rc);
    fflush(stdout);
}

static void ui_selftest_tick(void *a, UINT64 sched)
{
    (void)sched;
    (void)a;
    static int done = 0;
    if (done) return;
    done = 1;

    printf("[ui-selftest] mode before chord = %d (1=RUNNING); injecting Ctrl+Alt+Pause\n",
           (int)ui_mode());
    fflush(stdout);
    /* LCtrl 0x1D, LAlt 0x38, Pause — each down notifies input_router; the
     * chord completes (and fires) on the Pause down. */
    kbd_dev_key_down(0x1D);
    kbd_dev_key_down(0x38);
    kbd_dev_key_down(KBD_KEY_PAUSE);

    usleep(250000);   /* let the present worker run ui_tick -> draw_layer1_menu */

    int m = (int)ui_mode();
    UINT64 menu_px = hyp_surface_nonzero();
    int activated = (m == UI_MODE_ACTIVE && ui_is_guest_paused() && menu_px > 0);
    printf("[ui-selftest] mode after chord = %d (2=ACTIVE); guest_paused=%d; "
           "hypervisor_surface non-zero px = %llu -> %s\n",
           m, (int)ui_is_guest_paused(), (unsigned long long)menu_px,
           activated ? "ACTIVATED" : "NOT ACTIVATED");

    selftest_dump("ui");

    /* Resume leg: release + re-press the chord for a second rising edge so
     * ui_toggle leaves ACTIVE → the guest-pause gate's loop condition flips and
     * the vCPU resumes out of host_pause_idle.  Confirms the pause gate EXITS. */
    kbd_dev_key_up(KBD_KEY_PAUSE);
    kbd_dev_key_up(0x38);
    kbd_dev_key_up(0x1D);
    usleep(50000);
    kbd_dev_key_down(0x1D);
    kbd_dev_key_down(0x38);
    kbd_dev_key_down(0x58);
    usleep(250000);
    int m2 = (int)ui_mode();
    int resumed = (m2 == UI_MODE_RUNNING && !ui_is_guest_paused());
    printf("[ui-selftest] mode after 2nd chord = %d (1=RUNNING); guest_paused=%d -> %s\n",
           m2, (int)ui_is_guest_paused(), resumed ? "RESUMED" : "NOT RESUMED");
    kbd_dev_key_up(KBD_KEY_PAUSE);
    kbd_dev_key_up(0x38);
    kbd_dev_key_up(0x1D);

    if (activated && resumed)
        printf("[ui-selftest] PASS — hotkey toggled the hypervisor UI on (menu drawn, "
               "guest paused) and off (guest resumed)\n");
    else
        printf("[ui-selftest] FAIL — activate=%d resume=%d\n", activated, resumed);
    fflush(stdout);
}

/* SELFTEST=setup[:<secs>] (starts in pre-VM Setup — forced automatically): after vmm_main forces
 * the Del→Setup branch, confirm the Setup UI is up (mode SETUP, rendered onto
 * hypervisor_surface), optionally dump it (§selftest dump=), then inject Esc to drive
 * Setup to its UI_SETUP_EXIT_RUNNING exit so the pre-VM loop releases and the
 * guest boots.  Proves Del→Setup enters AND cleanly exits to the guest. */
static void setup_selftest_tick(void *a, UINT64 sched)
{
    (void)sched;
    (void)a;
    static int done = 0;
    if (done) return;
    done = 1;

    int m = (int)ui_mode();
    UINT64 px = hyp_surface_nonzero();
    int in_setup = (m == UI_MODE_SETUP && px > 0);
    printf("[setup-selftest] mode = %d (4=SETUP); hypervisor_surface non-zero px = %llu -> %s\n",
           m, (unsigned long long)px, in_setup ? "SETUP RENDERED" : "NOT IN SETUP");

    selftest_dump("setup");

    /* Esc at the root form -> UI_SETUP_EXIT_RUNNING -> leave_setup_direct -> RUNNING. */
    kbd_dev_key_down(0x01);
    kbd_dev_key_up(0x01);
    usleep(250000);
    int m2 = (int)ui_mode();
    int exited = (m2 == UI_MODE_RUNNING);
    printf("[setup-selftest] after Esc: mode = %d (1=RUNNING) -> %s\n",
           m2, exited ? "EXITED TO GUEST" : "STILL IN SETUP");
    if (in_setup && exited)
        printf("[setup-selftest] PASS — Del→Setup entered the Setup UI and exited to the guest\n");
    else
        printf("[setup-selftest] FAIL — entered=%d exited=%d\n", in_setup, exited);
    fflush(stdout);
}

/* Inject one keystroke (down+up) the way a real key arrives, and give the
 * present worker a frame or two to drain it through ui_tick. */
static void inject_key(UINT16 k)
{
    /* HID_LAT=1 — §hid-lat: 누름 · 누른 채 기다림 · 뗌 세 구간 중 하나라도 50 ms 넘게 길어지면 한 줄 (키 번짐 = 게스트가 본
     * 누른 시간이 250 ms 를 넘음 — 주입기의 잠이 길었나, 뗌의 동기 드레인 (kbd_dev → 라우터 → 장치) 이 막혔나) */
    static int lat = -1;
    if (lat < 0) { const char *e = getenv("HID_LAT"); lat = e && *e == '1'; }
    const UINT64 t0 = lat ? tsc_rdtsc() : 0;
    kbd_dev_key_down(k);
    const UINT64 t1 = lat ? tsc_rdtsc() : 0;
    usleep(120000);
    const UINT64 t2 = lat ? tsc_rdtsc() : 0;
    kbd_dev_key_up(k);
    if (lat) {
        const UINT64 t3 = tsc_rdtsc(), dn = tsc_to_us(t1 - t0), sl = tsc_to_us(t2 - t1), up = tsc_to_us(t3 - t2);
        if (dn > 50000 || sl > 170000 || up > 50000)
            serial_printf("[key-lat] sc %x · 누름 %lu µs · 잠 %lu µs (120 000) · 뗌 %lu µs\n", (UINT64)k, dn, sl, up);
    }
    usleep(200000);
}

/* ASCII → PS/2 set-1 make scancode (inverse of ui_console.c con_sc_to_ascii,
 * lowercase/digits/space only — the console parser is case-insensitive and its
 * commands use no other glyphs).  0 = unmapped. */
static UINT16 ascii_to_sc(char c)
{
    if (c >= '1' && c <= '9') return 0x02 + (UINT16)(c - '1');
    if (c == '0') return 0x0B;
    if (c >= 'A' && c <= 'Z') c += 32;
    static const char r1[] = "qwertyuiop";   /* 0x10.. */
    static const char r2[] = "asdfghjkl";    /* 0x1E.. */
    static const char r3[] = "zxcvbnm";      /* 0x2C.. */
    for (int i = 0; r1[i]; i++) if (r1[i] == c) return 0x10 + (UINT16)i;
    for (int i = 0; r2[i]; i++) if (r2[i] == c) return 0x1E + (UINT16)i;
    for (int i = 0; r3[i]; i++) if (r3[i] == c) return 0x2C + (UINT16)i;
    if (c == ' ')  return 0x39;
    if (c == '-')  return 0x0C;
    if (c == '.')  return 0x34;
    if (c == '\\') return 0x2B;
    if (c == '/')  return 0x35;
    if (c == ';')  return 0x27;
    if (c == '=')  return 0x0D;
    if (c == '[')  return 0x1A;
    if (c == ']')  return 0x1B;
    if (c == '\'') return 0x28;
    if (c == ',')  return 0x33;   /* `control desk.cpl,,3` — a control-panel page by index */
    if (c == '`')  return 0x29;
    return 0;
}

/* KEY_PATH=<file>: prun's headless analogue of qrun's QMP send-key.  On
 * SIGUSR2 the VMM reads one directive line from <file> and replays it as real
 * key events so prun can drive the key-driven debug console.  Directives:
 *   open        — Ctrl+Alt+B chord (modifiers HELD) → ui_enter_console
 *   cmd <text>  — type <text> then Enter
 *   cont        — type "cont" + Enter (leave the console)
 *   click [dx dy] — nudge cursor then left-click
 *   drag [amp reps step] — hold-and-jog the cursor L/R (window drag)
 *   shift <key> [n] — LShift held + <key> tapped n times
 *   win <key>   — Win (E0 5B) held + <key> (`win r` = Run dialog · in-guest, no host focus)
 * Everything after `open` is plain keystrokes, so it only does something while
 * the console (or another keyboard consumer) is the active input sink. */
static volatile sig_atomic_t g_key_req;
static const char *g_key_path;
static void key_sig(int s) { (void)s; g_key_req = 1; }

/* Press <sc> with LShift held — for glyphs that need shift (':' = Shift+';',
 * uppercase letters).  Base scancode is the unshifted key. */
static void inject_key_shift(UINT16 sc)
{
    kbd_dev_key_down(0x2A);   /* LShift down */
    usleep(40000);
    inject_key(sc);           /* base key make+break */
    kbd_dev_key_up(0x2A);     /* LShift up */
    usleep(60000);
}

static void key_inject_text(const char *s)
{
    for (; *s; s++) {
        char c = *s;
        if (c == ':') { inject_key_shift(0x27); continue; }        /* Shift+; */
        if (c == '"') { inject_key_shift(0x28); continue; }        /* Shift+' — .reg 줄 */
        if (c == '>') { inject_key_shift(0x34); continue; }        /* Shift+. — 리다이렉트 */
        if (c == '_') { inject_key_shift(0x0C); continue; }        /* Shift+- */
        if (c >= 'A' && c <= 'Z') { inject_key_shift(ascii_to_sc(c)); continue; }
        {   /* the rest of the US layout's shifted glyphs — a Linux shell line needs | & $ ( ) { } < ? + ~ (11-29) */
            static const char sh[] = "!@#$%^&*()|{}<?+~", base[] = "1234567890\\[],/=`";
            const char *q = strchr(sh, c);
            if (c && q) { inject_key_shift(ascii_to_sc(base[q - sh])); continue; }
        }
        UINT16 sc = ascii_to_sc(c);
        if (sc) inject_key(sc);
    }
}

/* Named navigation/edit key -> PS/2 set-1 make scancode (E0-prefixed for the
 * grey arrows).  0 = unmapped.  Shared by the `key` and `keysnap` directives. */
static int g_named_key_shift;   /* set by named_key_sc for shifted names */
static UINT16 named_key_sc(const char *k)
{
    g_named_key_shift = 0;
    if      (!strcmp(k, "down"))  return KBD_KEY_E0(0x50);
    else if (!strcmp(k, "up"))    return KBD_KEY_E0(0x48);
    else if (!strcmp(k, "left"))  return KBD_KEY_E0(0x4B);
    else if (!strcmp(k, "right")) return KBD_KEY_E0(0x4D);
    else if (!strcmp(k, "enter")) return 0x1C;
    else if (!strcmp(k, "esc"))   return 0x01;
    else if (!strcmp(k, "del"))   return KBD_KEY_E0(0x53);   /* grey Delete — BIOS Setup entry */
    else if (!strcmp(k, "tab"))   return 0x0F;
    else if (!strcmp(k, "ralt"))  return KBD_KEY_E0(0x38);
    else if (!strcmp(k, "hangul")) return KBD_KEY_HANGUL;
    else if (!strcmp(k, "hanja")) return KBD_KEY_HANJA;
    else if (!strcmp(k, "lshift")) return 0x2A;              /* a modifier on its own (§mac-ins Press the key) */
    else if (!strcmp(k, "lctrl"))  return 0x1D;
    else if (!strcmp(k, "lalt"))   return 0x38;
    else if (!strcmp(k, "tilde")) { g_named_key_shift = 1; return 0x29; }   /* Shift+` — DOS 8.3 이름 (PREHIS~2) */
    else if (!strcmp(k, "bksp"))  return 0x0E;
    else if (!strcmp(k, "backspace")) return 0x0E;
    /* F1..F12 (set-1 scancodes; F11/F12 are the later two-byte-free 0x57/0x58).
     * Needed the moment a real period BIOS is in the loop: Award parks POST on
     * "Press F1 to continue, DEL to enter SETUP" after any CMOS complaint, and
     * `del` alone could only take the harness into Setup, never past the
     * prompt.  DOS-era apps use the F-row heavily for the same reason. */
    else if (k[0] == 'f' && k[1] >= '1' && k[1] <= '9' && (k[2] == 0 ||
             (k[1] == '1' && (k[2] == '0' || k[2] == '1' || k[2] == '2') && k[3] == 0))) {
        int n = (k[2] == 0) ? (k[1] - '0') : (10 + (k[2] - '0'));
        return (n <= 10) ? (UINT16)(0x3B + n - 1) : (UINT16)(0x57 + n - 11);
    }
    /* Named punctuation.  The single-char arm below can already reach most of
     * these, but a shell cannot pass ' ' or '\\' as one argument without
     * quoting games, and every caller that wants to type a PATH needs exactly
     * those.  Measured: driving Program Manager's 파일>실행 to launch
     * `mplayer c:\i00.avi` was impossible until this existed — `space`,
     * `colon`, `backslash` and `period` were all silently dropped and the
     * command line came out as `mplayerci00avi`. */
    else if (!strcmp(k, "space"))     return 0x39;
    else if (!strcmp(k, "backslash")) return 0x2B;
    else if (!strcmp(k, "period") || !strcmp(k, "dot")) return 0x34;
    else if (!strcmp(k, "slash"))     return 0x35;
    else if (!strcmp(k, "minus") || !strcmp(k, "dash")) return 0x0C;
    else if (!strcmp(k, "semicolon")) return 0x27;
    else if (!strcmp(k, "equal"))     return 0x0D;
    else if (!strcmp(k, "comma"))     return 0x33;
    else if (!strcmp(k, "home"))   return KBD_KEY_E0(0x47);
    else if (!strcmp(k, "end"))    return KBD_KEY_E0(0x4F);
    else if (!strcmp(k, "pgup"))   return KBD_KEY_E0(0x49);
    else if (!strcmp(k, "pgdn"))   return KBD_KEY_E0(0x51);
    else if (!strcmp(k, "ins"))    return KBD_KEY_E0(0x52);
    /* SHIFTED names.  named_key_sc returns the base scancode and raises this
     * flag; the caller injects it with Shift held, the same way an uppercase
     * letter goes out.  `colon` is the one a DOS path cannot do without. */
    else if (!strcmp(k, "colon"))     { g_named_key_shift = 1; return 0x27; }
    else if (!strcmp(k, "underscore")) { g_named_key_shift = 1; return 0x0C; }
    else if (!strcmp(k, "plus"))      { g_named_key_shift = 1; return 0x0D; }
    else if (!strcmp(k, "asciitilde")) { g_named_key_shift = 1; return 0x29; }
    else if (!strcmp(k, "greater"))   { g_named_key_shift = 1; return 0x34; }   /* `>` — 리다이렉트 */
    else if (!strcmp(k, "pipe"))      { g_named_key_shift = 1; return 0x2B; }   /* `|` */
    else if (k[0] == 'f' && k[1] >= '0' && k[1] <= '9') {  /* f1..f12 */
        int n = atoi(k + 1);
        static const UINT16 fsc[12] = { 0x3B,0x3C,0x3D,0x3E,0x3F,0x40,
                                        0x41,0x42,0x43,0x44,0x57,0x58 };
        if (n >= 1 && n <= 12) return fsc[n - 1];
    }
    else if (k[0] && k[1] == '\0') {  /* single printable char (e.g. Y/N prompt) */
        return ascii_to_sc(k[0]);
    }
    return 0;
}

static void key_pump_tick(void *a, UINT64 sched)
{
    (void)sched;
    (void)a;
    if (!g_key_req || !g_key_path) return;
    g_key_req = 0;
    FILE *f = fopen(g_key_path, "r");
    if (!f) return;
    char line[256];
    if (fgets(line, sizeof line, f)) {
        char *nl = strpbrk(line, "\r\n"); if (nl) *nl = 0;
        if (!strcmp(line, "open")) {
            kbd_dev_key_down(0x1D);                  /* Ctrl */
            kbd_dev_key_down(0x38);                  /* Alt  */
            usleep(60000);
            kbd_dev_key_down(0x30); usleep(60000);   /* B down */
            kbd_dev_key_up(0x30);   usleep(60000);   /* B up  */
            kbd_dev_key_up(0x38);                    /* Alt up  */
            kbd_dev_key_up(0x1D);                    /* Ctrl up */
            usleep(200000);
            printf("[key] open: Ctrl+Alt+B\n");
        } else if (!strncmp(line, "hold ", 5)) {
            /* HOLD one named key down for N ms, then release —  `key` taps, and a
             * tap cannot walk a platformer.  Keen's smooth scroll only crosses an
             * 8-pixel boundary while the player is MOVING, so a snapshot of a
             * standing player reproduces the setup but never the symptom: measured
             * 2026-07-29, 1034 frames from the keen-boundary snapshot with pan
             * pinned at 1 and not one boundary crossing.
             *
             * Same rationale as `drag` for the mouse: the interesting state is the
             * one that only exists while an input is HELD, so the harness has to be
             * able to hold it.  The sleep runs on this worker thread, not the vCPU,
             * so the guest keeps running and its keyboard repeat behaves normally.
             *   hold <key> [ms]        (default 2000 ms) */
            char k[32] = {0}; int ms = 2000;
            sscanf(line + 5, "%31s %d", k, &ms);
            UINT16 sc = named_key_sc(k);
            if (!sc) { printf("[key] hold: unknown key '%s'\n", k); }
            else {
                kbd_dev_key_down(sc);
                usleep((useconds_t)ms * 1000);
                kbd_dev_key_up(sc);
                printf("[key] hold %s %dms\n", k, ms);
            }
        } else if (!strcmp(line, "ui")) {
            /* Toggle the hypervisor UI (input_router
             * check_hotkeys).  The `open` twin above reaches the DEBUG console;
             * this reaches the Layer-1 menu / Setup / Snapshot Manager, which had
             * no headless entry point at all.  Added 2026-07-29 while fixing the
             * presenter gate that left those screens unrepainted — a host UI that
             * cannot be opened without a human is a host UI whose repaint bugs
             * only humans can find. */
            /* Ctrl+Alt+Pause since the F12 backup chord went away (2026-11-18).
             * Pause is self-releasing (no break byte) — one down is the edge. */
            kbd_dev_key_down(0x1D);                  /* Ctrl */
            kbd_dev_key_down(0x38);                  /* Alt  */
            usleep(60000);
            kbd_dev_key_down(KBD_KEY_PAUSE); usleep(60000);
            kbd_dev_key_up(KBD_KEY_PAUSE);   usleep(60000);
            kbd_dev_key_up(0x38);                    /* Alt up  */
            kbd_dev_key_up(0x1D);                    /* Ctrl up */
            usleep(200000);
            printf("[key] ui: Ctrl+Alt+Pause\n");
        } else if (!strcmp(line, "reset")) {         /* a cold reset, as port CF9 asks for it */
            extern void host_reset_cold(void);
            serial_printf("[key] reset\n");
            host_reset_cold();                       /* does not return */
        } else if (!strcmp(line, "altf4")) {
            /* Alt+F4 chord (Alt HELD) — Win3.1 Program Manager "End session"
             * (follow with `enter` to confirm), to drive a headless exit-to-DOS
             * and catch the Cirrus packed-mode-off transition. */
            kbd_dev_key_down(0x38);                  /* Alt down */
            usleep(60000);
            inject_key(0x3E);                        /* F4 make+break */
            usleep(60000);
            kbd_dev_key_up(0x38);                    /* Alt up */
            usleep(200000);
            printf("[key] altf4\n");
        } else if (!strncmp(line, "cmd ", 4)) {
            key_inject_text(line + 4);
            inject_key(0x1C);                        /* Enter */
            printf("[key] cmd: %s\n", line + 4);
        } else if (!strcmp(line, "cont") || !strcmp(line, "close")) {
            key_inject_text("cont");
            inject_key(0x1C);
            printf("[key] cont\n");
        } else if (!strncmp(line, "poke ", 5)) {
            /* Write guest PHYSICAL memory: "poke <hexaddr> <hexbyte> [<hexbyte>...]" (≤16 B).
             * The mirror of `peek` — lets an experiment change one guest variable in a running
             * game (2026-10-31: pin Pandemonium's frame-skip level) without patching its disk.
             * mem_write8 is the JIT's own store funnel, so the SMC guard sees it. */
            UINT32 addr = 0; char *q = line + 5; char *e;
            addr = (UINT32)strtoul(q, &e, 16); q = e;
            int n = 0;
            while (n < 16) { unsigned long b = strtoul(q, &e, 16); if (e == q) break; q = e;
                             mem_write8(addr + (UINT32)n, (UINT8)b); n++; }
            printf("[poke] %x: %d B\n", addr, n);
            fflush(stdout);
        } else if (!strncmp(line, "peek ", 5)) {
            /* Read guest PHYSICAL memory: "peek <hexaddr> [len]".  Works under any
             * exec mode (reads guest RAM directly) — lets us compare what HV vs JIT
             * leaves at a derail target address. */
            UINT32 addr = 0, len = 16;
            sscanf(line + 5, "%x %u", &addr, &len);
            if (len > 64) len = 64;
            char buf[3*64+1]; int o = 0;
            for (UINT32 i = 0; i < len; i++)
                o += snprintf(buf + o, sizeof buf - o, "%02x ", (unsigned)mem_read8(addr + i));
            printf("[peek] %x: %s\n", addr, buf);
            fflush(stdout);
        } else if (!strncmp(line, "vramdump ", 9)) {
            /* Dump raw VRAM to a file for a byte-exact A/B vs 86Box `vramdump`.
             * After the Cirrus 86Box-model rewrite our VRAM is plane-interleaved
             * (vram[(o<<2)|plane]) — the SAME representation 86Box dumps — so the
             * two files compare directly.  4MB (GD5446), matching 86Box. */
            /* `vramdump <path> [bytes]` — bytes defaults to 4 MB (GD5446 · 86Box A/B); a bigger card
             * (Voodoo3 16 MB) passes its size.  Capped by the device's own VRAM size. */
            char path[512]; unsigned long want = 4ul * 1024 * 1024;
            if (sscanf(line + 9, "%511s %li", path, (long *)&want) < 1) path[0] = 0;
            UINT8 *vram = vga_device_get_vram();
            UINT32 have = vga_device_get_vram_size();
            if (have && want > have) want = have;
            FILE *vf = vram && path[0] ? fopen(path, "wb") : NULL;
            if (vf) {
                size_t n = fwrite(vram, 1, want, vf);
                fclose(vf);
                printf("[vramdump] %s (%zu bytes)\n", path, n);
            } else {
                printf("[vramdump] %s failed (vram=%p)\n", path, (void *)vram);
            }
            fflush(stdout);
        } else if (!strncmp(line, "ramdump ", 8)) {
            /* Dump guest RAM as the guest sees it (guest_pages[] — SMRAM/ROM
             * overlays included) for an offline page compare against disk files. */
            FILE *rf = fopen(line + 8, "wb");
            UINTN pg = 0;
            if (rf) {
                for (; pg < g_guest_num_pages; pg++)
                    if (fwrite(guest_pages[pg], 1, GUEST_PAGE_SIZE, rf) != GUEST_PAGE_SIZE) break;
                fclose(rf);
            }
            /* Pages whose backing is not the linear RAM block (remapped: ROM
             * shadow, SMRAM, VGA windows, …) — listed as ranges. */
            {
                UINTN run0 = 0; BOOLEAN in = FALSE;
                for (UINTN i = 0; i <= g_guest_num_pages; i++) {
                    BOOLEAN rem = i < g_guest_num_pages &&
                                  guest_pages[i] != guest_pages[0] + i * GUEST_PAGE_SIZE;
                    if (rem && !in) { run0 = i; in = TRUE; }
                    if (!rem && in) {
                        printf("[ramdump] remapped gpa %lx-%lx\n", (unsigned long)(run0 << 12),
                               (unsigned long)((i << 12) - 1));
                        in = FALSE;
                    }
                }
            }
            printf("[ramdump] %s (%lu pages)\n", line + 8, (unsigned long)pg);
            fflush(stdout);
        } else if (!strncmp(line, "vgatrace ", 9)) {
            /* Flush the VGA activity recorder to a file (VGATRACE=1 to arm).
             * Decoded by tools/decode-vga-trace.py: this is the measurement the
             * device verifier's scenario set is derived FROM. */
            vgatr_dump(line + 9);
            fflush(stdout);
        } else if (!strncmp(line, "note ", 5)) {
            /* Phase marker in the trace ("now entering the game", "now quitting")
             * so a recording can be cut into the app phases it covers. */
            vgatr_note((UINT32)strtoul(line + 5, NULL, 0));
            printf("[note] %s\n", line + 5);
            fflush(stdout);
        } else if (!strcmp(line, "qsave") || !strcmp(line, "qload")) {
            /* Quick Save / Quick Load as the hotkey does it (input_router → ui_request_quick_* → ui_tick
             * runs it on the present thread) — the two have no default binding, so a run can't press them. */
            extern void ui_request_quick_save(void);
            extern void ui_request_quick_load(void);
            if (line[1] == 's') ui_request_quick_save(); else ui_request_quick_load();
            printf("[key] %s (quick %s requested)\n", line, line[1] == 's' ? "save" : "load");
        } else if (!strncmp(line, "key ", 4)) {
            /* Inject a single named key (icon navigation): down/up/left/right/enter/esc. */
            const char *k = line + 4;
            UINT16 sc = named_key_sc(k);
            /* Shifted names (colon/underscore/plus) go out with Shift held, the
             * same path an uppercase letter takes — see named_key_sc. */
            if (sc) { if (g_named_key_shift) inject_key_shift(sc); else inject_key(sc); }
            printf("[key] key %s\n", k);
        } else if (!strncmp(line, "win ", 4)) {
            /* Hold LWin (E0 5B) and tap ONE mapped key — Win+R (Run) without the host's SendInput, which needs the VMM window in front
             * and misfired while the PC was in use (12-07 xpwork: Win+R lost → the next text and Enter went to XP's shut-down dialog → standby). */
            const char *k = line + 4;
            UINT16 sc = named_key_sc(k);
            kbd_dev_key_down(KBD_KEY_E0(0x5B));
            usleep(60000);
            if (sc) inject_key(sc);
            kbd_dev_key_up(KBD_KEY_E0(0x5B));
            usleep(120000);
            printf("[key] win %s\n", k);
        } else if (!strncmp(line, "shift ", 6)) {
            /* shift <key> [n] — LShift held while ONE mapped key is tapped n times (Manager: Shift+Up/Down §mach-order) */
            char k[32] = {0}; int n = 1;
            sscanf(line + 6, "%31s %d", k, &n);
            UINT16 sc = named_key_sc(k);
            kbd_dev_key_down(0x2A);
            usleep(60000);
            for (int i = 0; sc && i < n; i++) inject_key(sc);
            kbd_dev_key_up(0x2A);
            usleep(120000);
            printf("[key] shift %s x%d\n", k, n);
        } else if (!strncmp(line, "alt ", 4)) {
            /* Hold LAlt and tap ONE mapped key — the missing modifier chord.
             * Alt+Space  = top-level window system menu (Program Manager).
             * Alt+-       = MDI child system menu (e.g. the "Main" group).
             * Alt+<letter> = menu accelerator.  Keyboard window-move repro
             * (small quantized displacement → Cirrus drag-tear):
             *   alt space  →  key m  →  key right ×4  →  key enter          */
            const char *k = line + 4;
            UINT16 sc;
            if      (!strcmp(k, "space"))                    sc = 0x39;
            else if (!strcmp(k, "-") || !strcmp(k, "hyphen")) sc = 0x0C;
            else                                             sc = named_key_sc(k);
            kbd_dev_key_down(0x38);        /* LAlt down */
            usleep(60000);
            if (sc) inject_key(sc);
            kbd_dev_key_up(0x38);          /* LAlt up */
            usleep(120000);
            printf("[key] alt %s\n", k);
        } else if (!strncmp(line, "ctrl ", 5)) {
            /* Hold LCtrl and tap ONE mapped key — the Ctrl twin of `alt` above.
             * DOS games use Ctrl chords to quit (Prince of Persia: Ctrl+Q), which
             * is exactly the mode-restore transition worth driving headlessly. */
            const char *k = line + 5;
            UINT16 sc;
            if      (!strcmp(k, "space"))                    sc = 0x39;
            else if (!strcmp(k, "-") || !strcmp(k, "hyphen")) sc = 0x0C;
            else                                             sc = named_key_sc(k);
            kbd_dev_key_down(0x1D);        /* LCtrl down */
            usleep(60000);
            if (sc) inject_key(sc);
            kbd_dev_key_up(0x1D);          /* LCtrl up */
            usleep(120000);
            printf("[key] ctrl %s\n", k);
        } else if (!strncmp(line, "ctrlalt ", 8)) {
            /* Hold LCtrl+LAlt and tap ONE mapped key — the user hotkeys (Setup ▶ Tools ▶
             * Hotkey Bindings require Ctrl and/or Alt), e.g. a Fast Forward binding. */
            const char *k = line + 8;
            UINT16 sc = named_key_sc(k);
            kbd_dev_key_down(0x1D); kbd_dev_key_down(0x38);   /* LCtrl, LAlt down */
            usleep(60000);
            if (sc) inject_key(sc);
            kbd_dev_key_up(0x38); kbd_dev_key_up(0x1D);
            usleep(120000);
            printf("[key] ctrlalt %s\n", k);
        } else if (!strncmp(line, "keysnap ", 8)) {
            /* Inject a named key, let the guest consume it and enter the code path
             * it triggers, then save a debug snapshot (SNAPDBG.BIN).  A repeatable
             * "capture the moment right after this key" hook: baking the keystroke
             * into an initial-state snapshot removes the interactive step from a
             * repro (e.g. win31kr-dosbox: Enter -> DOS box).  Runs on the present-
             * worker thread — same proven-safe path as ui_snapshot_quick_save /
             * snap_paused_test_tick (KVM vcpu ioctls from a non-vCPU thread).
             * Capture under HV so the guest actually reaches the target state; the
             * emitted SNAPDBG resumes under either engine.
             *
             * `keysnap <key> [delay_ms]` — the optional delay picks WHICH moment is
             * saved: 0 (default) keeps the key pending in the i8042 queue (the
             * snapshot carries it and the guest consumes it after load); N lets the
             * guest run N ms past the key first.  It is a property of this capture,
             * not of the snapshot — nothing about it is stored.  (The console's
             * `keysnap` has no delay on purpose: the guest is stopped while the
             * console is up, so the key always stays pending there — §8.2.) */
            char kbuf[32];
            snprintf(kbuf, sizeof kbuf, "%.31s", line + 8);
            char *sp = strchr(kbuf, ' ');
            unsigned long delay = 0;
            if (sp) { *sp = 0; delay = strtoul(sp + 1, NULL, 0); }
            const char *k = kbuf;
            UINT16 sc = named_key_sc(k);
            if (sc) { if (g_named_key_shift) inject_key_shift(sc); else inject_key(sc); }
            if (delay) usleep(delay * 1000);
            tsc_pause_begin();
            EFI_STATUS st = snapshot_save_debug();
            tsc_pause_end();
            printf("[keysnap] key=%s delay=%lums -> SNAPDBG.BIN saved=0x%llx\n",
                   k, delay, (unsigned long long)st);
        } else if (!strncmp(line, "mmove ", 6)) {
            /* Pure cursor MOTION, no button — the one input a `click` cannot
             * isolate, because its own nudge is followed by a press whose hover
             * change repaints the menu and hides whether the motion alone did.
             * Added 2026-07-29 to test exactly that: while the host UI is up the
             * guest is frozen, so a moving cursor is the only thing changing on
             * the screen, and if the presenter's gate does not notice it the
             * cursor sits still until something else repaints. */
            int dx = 0, dy = 0;
            sscanf(line + 6, "%d %d", &dx, &dy);
            mouse_dev_report((INT16)dx, (INT16)dy, 0, 0);
            printf("[key] mmove dx=%d dy=%d\n", dx, dy);
        } else if (!strcmp(line, "click") || !strncmp(line, "click ", 6)) {
            /* Headless left-click at the current cursor position (optionally nudge
             * by "click <dx> <dy>" first).  Drives the same mouse_dev -> i8042 aux
             * (IRQ12) path a real click takes — the V86 DOS mouse driver (INT 33h)
             * excursion that trips the fallback bug. */
            /* "click <dx> <dy> <ms>" — ms = how long the button stays down
             * (default 90).  Games that sample the button once per frame
             * (DH4PK) miss a 90 ms press; hold it across a frame. */
            int dx = 0, dy = 0, ms = 90;
            if (line[5]) sscanf(line + 6, "%d %d %d", &dx, &dy, &ms);
            if (ms < 1) ms = 90;
            if (dx || dy) { mouse_dev_report((INT16)dx, (INT16)dy, 0, 0); usleep(60000); }
            mouse_dev_report(0, 0, 0, 1);   /* left button DOWN */
            usleep((useconds_t)ms * 1000);
            mouse_dev_report(0, 0, 0, 0);   /* left button UP */
            printf("[key] click dx=%d dy=%d\n", dx, dy);
        } else if (!strcmp(line, "rclick")) {
            /* Right button down + up at the cursor (§mgr-mouse: the host UI's Esc). */
            mouse_dev_report(0, 0, 0, 2);
            usleep(90000);
            mouse_dev_report(0, 0, 0, 0);
            printf("[key] rclick\n");
        } else if (!strncmp(line, "wheel ", 6)) {
            /* "wheel <n>" — one report of n notches (+ = up / away from the user). */
            int n = 0;
            sscanf(line + 6, "%d", &n);
            mouse_dev_report(0, 0, (INT8)n, 0);
            printf("[key] wheel %d\n", n);
        } else if (!strcmp(line, "drag") || !strncmp(line, "drag ", 5)) {
            /* Headless window-DRAG: hold the left button and jog the cursor back
             * and forth HORIZONTALLY at the same coordinates — press, move right,
             * release, press, move left (back to origin), release, repeat.  Unlike
             * `click` (which reports motion with NO button, then presses in place),
             * a drag reports every motion step with the left button HELD
             * (buttons=1), so Windows' window-move modal loop tracks a real
             * WM_MOUSEMOVE stream and redraws through the Cirrus 0xA0000 bank
             * window at each step — the sequence that accumulates the Win3.1 Cirrus
             * drag-corruption VRAM damage.  Position the cursor over the target
             * window's title bar first (e.g. `click <dx> <dy>` to nudge+focus).
             *   drag [amp] [reps] [step]
             *     amp  = px displacement of each one-way stroke  (default 120)
             *     reps = back-and-forth cycles                   (default 4)
             *     step = px per motion event while held          (default 12)
             * Motion usleeps run on this worker thread (not the vCPU), so the guest
             * processes each event between steps.  A large amp*reps can exceed
             * prun's ~60s ack window — keep it modest or raise the wait there. */
            int amp = 120, reps = 4, step = 12;
            if (line[4]) sscanf(line + 5, "%d %d %d", &amp, &reps, &step);
            if (amp  < 0) amp  = -amp;
            if (step < 1) step = 12;
            if (reps < 1) reps = 1;
            int strokes = 0;
            for (int r = 0; r < reps; r++) {
                /* dir = +1 (rightward stroke) then -1 (leftward, back to origin) */
                for (int dir = +1; dir >= -1; dir -= 2) {
                    mouse_dev_report(0, 0, 0, 1);         /* press in place */
                    usleep(80000);
                    for (int moved = 0; moved < amp; moved += step) {
                        int d = (amp - moved < step) ? (amp - moved) : step;
                        mouse_dev_report((INT16)(dir * d), 0, 0, 1);  /* held move */
                        usleep(50000);
                    }
                    mouse_dev_report(0, 0, 0, 0);         /* release */
                    usleep(120000);
                    strokes++;
                }
            }
            printf("[key] drag amp=%d reps=%d step=%d strokes=%d\n",
                   amp, reps, step, strokes);
        } else {
            printf("[key] unknown directive: %s\n", line);
        }
    }
    fclose(f);
    fflush(stdout);
}

/* SELFTEST=memview[:<secs>] (starts in pre-VM Setup — forced automatically): from the pre-VM
 * Setup screen, drive Setup → Tools → Diagnostics → "View Memory" with the same
 * keystrokes a user would (Tab×4 to the Tools tab, Enter into Diagnostics, ↓×3
 * to "View Memory", Enter), confirm the Memory Viewer (UI-campaign incr 3)
 * actually entered + rendered through the shared present path, optionally dump it
 * (§selftest dump=), then Esc back out (MEMVIEW→SETUP→RUNNING) so the guest boots.
 * Proves linking ui_memview made it render with no per-app output work. */
static void memview_selftest_tick(void *a, UINT64 sched)
{
    (void)sched;
    (void)a;
    static int done = 0;
    if (done) return;
    done = 1;

    if (ui_mode() != UI_MODE_SETUP) {
        printf("[memview-selftest] not in SETUP (mode=%d) — abort\n", (int)ui_mode());
        fflush(stdout);
        return;
    }
    printf("[memview-selftest] in SETUP; navigating Tools→Diagnostics→View Memory\n");
    fflush(stdout);

    for (int i = 0; i < 4; i++) inject_key(0x0F);   /* Tab → Tools tab */
    inject_key(0x1C);                               /* Enter → Diagnostics submenu */
    for (int i = 0; i < 6; i++) inject_key(0x0148); /* ↑ (E0 0x48) → pin to top selectable (View Host Log) */
    for (int i = 0; i < 2; i++) inject_key(0x0150); /* ↓ (E0 0x50) → "View Memory" (Host Log→Exec→Memory) */
    inject_key(0x1C);                               /* Enter → Memory Viewer */
    usleep(200000);

    int m = (int)ui_mode();
    UINT64 px = hyp_surface_nonzero();
    int rendered = (m == UI_MODE_MEMVIEW && px > 0);
    printf("[memview-selftest] mode = %d (8=MEMVIEW); hypervisor_surface non-zero px = %llu -> %s\n",
           m, (unsigned long long)px, rendered ? "MEMVIEW RENDERED" : "NOT IN MEMVIEW");

    if (rendered) selftest_dump("memview");

    /* Edit test (user flagged the memory-edit feature): the viewer opens at DS:0,
     * and at pre-VM the guest DS base is 0, so the cursor sits at linear 0.  Toggle
     * edit mode (F2) and type the two hex nibbles 'a','5' → the byte should become
     * 0xA5 in guest_pages[0][0], the MAP_SHARED mmap KVM presents to the guest =
     * proof the edit reaches guest-visible memory (not just the host view). */
    int edit_ok = 0;
    if (rendered && guest_pages && guest_pages[0]) {
        UINT8 before = guest_pages[0][0];
        inject_key(0x3C);   /* F2 — toggle edit mode on */
        inject_key(0x1E);   /* 'a' (sc 0x1E) — high nibble A */
        inject_key(0x06);   /* '5' (PS/2 set-1 sc 0x06) — low nibble 5 → 0xA5 */
        usleep(150000);
        UINT8 after = guest_pages[0][0];
        edit_ok = (after == 0xA5);
        printf("[memview-selftest] edit: guest_pages[0][0] %02x -> %02x (want a5) -> %s\n",
               before, after, edit_ok ? "WRITE REACHED GUEST RAM" : "NOT WRITTEN");
        inject_key(0x3C);   /* F2 — toggle edit mode back off */
        /* Undo the edits (Ctrl+Z × a few) so the viewer is clean — restores the
         * byte AND clears undo_count, so Esc exits without the apply/discard
         * confirm.  Doubles as an undo check. */
        for (int i = 0; i < 3; i++) {
            kbd_dev_key_down(0x1D);            /* L Ctrl */
            usleep(40000);
            kbd_dev_key_down(0x2C); usleep(40000); kbd_dev_key_up(0x2C);   /* Z */
            usleep(40000);
            kbd_dev_key_up(0x1D);
            usleep(120000);
        }
        printf("[memview-selftest] after undo: guest_pages[0][0] = %02x (want %02x restored)\n",
               guest_pages[0][0], before);
    }

    inject_key(0x01);   /* Esc → MEMVIEW back to SETUP */
    inject_key(0x01);   /* Esc → pop Diagnostics sub-form to Tools root */
    inject_key(0x01);   /* Esc → SETUP root exits to RUNNING */
    usleep(150000);
    int m2 = (int)ui_mode();
    int exited = (m2 == UI_MODE_RUNNING);
    printf("[memview-selftest] after Esc×3: mode = %d (1=RUNNING) -> %s\n",
           m2, exited ? "EXITED TO GUEST" : "STUCK");
    if (rendered && edit_ok && exited)
        printf("[memview-selftest] PASS — Memory Viewer entered, rendered, edited guest RAM, and exited\n");
    else
        printf("[memview-selftest] FAIL — rendered=%d edit=%d exited=%d\n", rendered, edit_ok, exited);
    fflush(stdout);
}

/* SELFTEST=exec[:<secs>] (starts in pre-VM Setup — forced automatically): drive Setup → Tools →
 * Diagnostics → "View Execution State" (the item between Host Log and View Memory),
 * confirm the Execution State viewer (UI-campaign incr 4) entered + rendered its
 * disasm/registers/stack panes (Zydis-backed) through the shared present path, then
 * Esc back out so the guest boots.  Mirrors the Memory Viewer test. */
static void exec_selftest_tick(void *a, UINT64 sched)
{
    (void)sched;
    (void)a;
    static int done = 0;
    if (done) return;
    done = 1;

    if (ui_mode() != UI_MODE_SETUP) {
        printf("[exec-selftest] not in SETUP (mode=%d) — abort\n", (int)ui_mode());
        fflush(stdout);
        return;
    }
    printf("[exec-selftest] in SETUP; navigating Tools→Diagnostics→View Execution State\n");
    fflush(stdout);

    for (int i = 0; i < 4; i++) inject_key(0x0F);   /* Tab → Tools tab */
    inject_key(0x1C);                               /* Enter → Diagnostics submenu */
    for (int i = 0; i < 6; i++) inject_key(0x0148); /* ↑ pin to top selectable (View Host Log) */
    inject_key(0x0150);                             /* ↓ once → "View Execution State" */
    inject_key(0x1C);                               /* Enter → Execution State viewer */
    usleep(200000);

    int m = (int)ui_mode();
    UINT64 px = hyp_surface_nonzero();
    int rendered = (m == UI_MODE_EXEC && px > 0);
    printf("[exec-selftest] mode = %d (7=EXEC); hypervisor_surface non-zero px = %llu -> %s\n",
           m, (unsigned long long)px, rendered ? "EXEC RENDERED" : "NOT IN EXEC");

    if (rendered) selftest_dump("exec");

    inject_key(0x01);   /* Esc → EXEC back to SETUP */
    inject_key(0x01);   /* Esc → pop Diagnostics sub-form to Tools root */
    inject_key(0x01);   /* Esc → SETUP root exits to RUNNING */
    usleep(150000);
    int m2 = (int)ui_mode();
    int exited = (m2 == UI_MODE_RUNNING);
    printf("[exec-selftest] after Esc×3: mode = %d (1=RUNNING) -> %s\n",
           m2, exited ? "EXITED TO GUEST" : "STUCK");
    if (rendered && exited)
        printf("[exec-selftest] PASS — Execution State entered, rendered, and exited to the guest\n");
    else
        printf("[exec-selftest] FAIL — rendered=%d exited=%d\n", rendered, exited);
    fflush(stdout);
}

/* SELFTEST=hostlog[:<secs>] (starts in pre-VM Setup — forced automatically): two-part check for
 * the Host Log viewer (UI-campaign incr 5).  (1) Backend: emit a tagged marker via
 * the now-REAL serial.c and confirm it landed in the 128KB log ring (serial_log_get)
 * — proves the ring + per-port-filter + sink-policy routing works on the pivot (the
 * COM1 sink goes through the serial_hw_tx seam, no raw ports).  (2) Viewer: drive
 * Setup → Tools → Diagnostics → "View Host Log" (the first Diagnostics item),
 * confirm it enters + renders the ring, then Esc out so the guest boots. */
static int ring_contains(const char *needle)
{
    const char *buf; const UINT8 *src; UINT32 head, used;
    serial_log_get(&buf, &src, &head, &used);
    UINT32 start = (head - used) & (SERIAL_LOG_SIZE - 1);
    UINT32 nlen = 0; while (needle[nlen]) nlen++;
    if (used < nlen) return 0;
    for (UINT32 i = 0; i + nlen <= used; i++) {
        UINT32 m = 0;
        while (m < nlen && buf[(start + i + m) & (SERIAL_LOG_SIZE - 1)] == needle[m]) m++;
        if (m == nlen) return 1;
    }
    return 0;
}

static void hostlog_selftest_tick(void *a, UINT64 sched)
{
    (void)sched;
    (void)a;
    static int done = 0;
    if (done) return;
    done = 1;

    if (ui_mode() != UI_MODE_SETUP) {
        printf("[hostlog-selftest] not in SETUP (mode=%d) — abort\n", (int)ui_mode());
        fflush(stdout);
        return;
    }

    /* (1) Backend: emit a marker through the real serial path, confirm it reached
     * the ring (default sink policy = BOTH, so it goes to both COM1/stdout and the
     * ring; the ring is what the viewer reads). */
    serial_print("UI5_HOSTLOG_MARK\n");
    int in_ring = ring_contains("UI5_HOSTLOG_MARK");
    printf("[hostlog-selftest] marker in log ring = %d (%s)\n",
           in_ring, in_ring ? "ROUTING OK" : "NOT IN RING");

    /* (2) Viewer: navigate Setup → Diagnostics → "View Host Log" (first selectable). */
    printf("[hostlog-selftest] navigating Tools→Diagnostics→View Host Log\n");
    fflush(stdout);
    for (int i = 0; i < 4; i++) inject_key(0x0F);   /* Tab → Tools tab */
    inject_key(0x1C);                               /* Enter → Diagnostics submenu */
    for (int i = 0; i < 6; i++) inject_key(0x0148); /* ↑ pin to top selectable = "View Host Log" */
    inject_key(0x1C);                               /* Enter → Host Log viewer */
    usleep(200000);

    int m = (int)ui_mode();
    UINT64 px = hyp_surface_nonzero();
    int rendered = (m == UI_MODE_HOSTLOG && px > 0);
    printf("[hostlog-selftest] mode = %d (6=HOSTLOG); hypervisor_surface non-zero px = %llu -> %s\n",
           m, (unsigned long long)px, rendered ? "HOSTLOG RENDERED" : "NOT IN HOSTLOG");

    if (rendered) selftest_dump("hostlog");

    inject_key(0x01);   /* Esc → HOSTLOG back to SETUP */
    inject_key(0x01);   /* Esc → pop Diagnostics sub-form to Tools root */
    inject_key(0x01);   /* Esc → SETUP root exits to RUNNING */
    usleep(150000);
    int m2 = (int)ui_mode();
    int exited = (m2 == UI_MODE_RUNNING);
    printf("[hostlog-selftest] after Esc×3: mode = %d (1=RUNNING) -> %s\n",
           m2, exited ? "EXITED TO GUEST" : "STUCK");
    if (in_ring && rendered && exited)
        printf("[hostlog-selftest] PASS — serial ring captured the marker; Host Log rendered it and exited\n");
    else
        printf("[hostlog-selftest] FAIL — in_ring=%d rendered=%d exited=%d\n", in_ring, rendered, exited);
    fflush(stdout);
}

/* SELFTEST=picker[:<secs>] (pair with KVM_HOST_DISKS=<loop disk>): exercise the
 * picker FS backend directly — fs/volume.c (KEEP policy/enumeration/ref) over the
 * fs_posix kernel-mount backend.  Enumerate volumes (the kernel-mounted host data
 * partitions on the enumerated disks), browse one's root, read a file, and
 * round-trip a volume-ref.  Proves the FS-read TRANSFORM (our FAT/ext/NTFS readers
 * → kernel mount + POSIX) works.  Needs a loop disk whose data partition is
 * mounted — see tools/test-picker.sh. */
static void picker_selftest_tick(void *a, UINT64 sched)
{
    (void)sched;
    (void)a;
    static int done = 0;
    if (done) return;
    done = 1;

    fs_volume_init();                          /* (re)scan host_disk partitions */
    UINTN n = fs_volume_count(), vis = fs_volume_visible_count();
    printf("[picker-selftest] fs_volume_count=%u visible=%u\n", (unsigned)n, (unsigned)vis);

    int browsed = 0, read_ok = 0, ref_ok = 0;
    for (UINTN vi = 0; vi < vis; vi++) {
        UINTN real_idx; fs_volume_info_t info;
        if (EFI_ERROR(fs_volume_get_visible(vi, &real_idx, &info))) continue;
        const char *tn = info.type == FS_TYPE_FAT ? "FAT" : info.type == FS_TYPE_EXT ? "ext"
                       : info.type == FS_TYPE_NTFS ? "NTFS" : "?";
        printf("[picker-selftest] vol[%u] type=%s label=\"%s\" model=\"%s\"\n",
               (unsigned)real_idx, tn, info.label, info.disk_model);

        fs_volume_t *v;
        if (EFI_ERROR(fs_volume_open(real_idx, &v))) continue;
        fs_dir_t *d;
        if (!EFI_ERROR(fs_dir_open(v, "/", &d))) {
            fs_dirent_t ent;
            char firstfile[FS_NAME_MAX] = {0};
            while (!EFI_ERROR(fs_dir_read(d, &ent))) {
                printf("[picker-selftest]   %s%s (%llu)\n", ent.name,
                       ent.is_dir ? "/" : "", (unsigned long long)ent.size_bytes);
                if (!ent.is_dir && !firstfile[0]) snprintf(firstfile, sizeof firstfile, "%s", ent.name);
                browsed = 1;
            }
            fs_dir_close(d);

            if (firstfile[0]) {
                char path[FS_NAME_MAX + 2];
                snprintf(path, sizeof path, "/%s", firstfile);
                fs_file_t *f;
                if (!EFI_ERROR(fs_file_open(v, path, &f))) {
                    unsigned char buf[16]; UINTN br = 0;
                    if (!EFI_ERROR(fs_file_read(f, 0, buf, sizeof buf, &br)) && br > 0) {
                        read_ok = 1;
                        printf("[picker-selftest]   read %u bytes of %s: %02x %02x %02x %02x\n",
                               (unsigned)br, path, buf[0], buf[1], buf[2], buf[3]);
                    }
                    fs_file_close(f);
                }
                /* ref round-trip: encode (idx,path) -> ref -> resolve back to idx. */
                char ref[256];
                if (!EFI_ERROR(fs_volume_format_ref(real_idx, path, ref, sizeof ref))) {
                    printf("[picker-selftest]   ref=%s\n", ref);
                    UINTN ridx; const char *rpath;
                    if (!EFI_ERROR(fs_volume_resolve_ref(ref, &ridx, &rpath)) &&
                        ridx == real_idx && rpath && !strcmp(rpath, path))
                        ref_ok = 1;
                }
            }
        }
        fs_volume_close(v);
        if (browsed && read_ok && ref_ok) break;
    }

    if (browsed && read_ok && ref_ok)
        printf("[picker-selftest] PASS — fs_volume over fs_posix: enumerated, browsed, read a file, ref round-tripped\n");
    else
        printf("[picker-selftest] FAIL — browsed=%d read=%d ref=%d (need a mounted KVM_HOST_DISKS data partition)\n",
               browsed, read_ok, ref_ok);
    fflush(stdout);
}

/* SELFTEST=snap-paused[:<secs>]: the (b) thread-handoff probe.  After the guest is
 * booted, pause it (Ctrl+Alt+F12 → the vCPU parks in the pause gate, NOT in
 * KVM_RUN), then — FROM THIS present-worker thread — run a full snapshot
 * save_mem + load_mem (which call save/load_hw_state = KVM vcpu ioctls), then
 * un-pause.  If the guest keeps running cleanly afterward, KVM vcpu ioctls work
 * from a non-vCPU thread while the vCPU is parked → ui_snapshot can call the
 * engine inline (no marshaling).  If it corrupts the vCPU, the guest dies on
 * resume.  Fires once. */
static void snap_paused_test_tick(void *a, UINT64 sched)
{
    (void)sched;
    (void)a;
    static int done = 0;
    if (done) return;
    done = 1;

    /* pause */
    kbd_dev_key_down(0x1D); kbd_dev_key_down(0x38); kbd_dev_key_down(0x58);
    usleep(300000);
    int paused = (ui_mode() == UI_MODE_ACTIVE && (int)ui_is_guest_paused());
    printf("[snap-paused] paused: mode=%d guest_paused=%d\n", (int)ui_mode(), (int)ui_is_guest_paused());
    kbd_dev_key_up(0x58); kbd_dev_key_up(0x38); kbd_dev_key_up(0x1D);
    usleep(150000);

    /* full snapshot save+load FROM THIS WORKER THREAD while the guest is parked */
    UINT64 cap = 256ULL << 20, sz = 0;
    UINT8 *buf = malloc(cap);
    EFI_STATUS ss = buf ? snapshot_save_mem(buf, cap, &sz) : EFI_OUT_OF_RESOURCES;
    EFI_STATUS sl = (ss == EFI_SUCCESS) ? snapshot_load_mem(buf, sz) : EFI_ABORTED;
    free(buf);
    printf("[snap-paused] worker-thread snapshot (guest parked): save=0x%llx (%lluB) load=0x%llx\n",
           (unsigned long long)ss, (unsigned long long)sz, (unsigned long long)sl);

    /* un-pause and let the guest run on — if the worker-thread KVM ioctls were
     * unsafe, the restored vCPU state is corrupt and FreeDOS crashes here. */
    kbd_dev_key_down(0x1D); kbd_dev_key_down(0x38); kbd_dev_key_down(0x58);
    usleep(250000);
    kbd_dev_key_up(0x58); kbd_dev_key_up(0x38); kbd_dev_key_up(0x1D);
    usleep(150000);
    int resumed = (ui_mode() == UI_MODE_RUNNING);
    printf("[snap-paused] after resume: mode=%d -> %s\n", (int)ui_mode(),
           resumed ? "RESUMED" : "STUCK");
    if (paused && ss == EFI_SUCCESS && sl == EFI_SUCCESS && resumed)
        printf("[snap-paused] save/load OK from the present-worker thread; watch for a clean guest below "
               "(if FreeDOS keeps running, no vCPU-thread marshaling is needed)\n");
    else
        printf("[snap-paused] FAIL — paused=%d save=%d load=%d resumed=%d\n",
               paused, ss == EFI_SUCCESS, sl == EFI_SUCCESS, resumed);
    fflush(stdout);
}

/* Boot auto-load verification (vmm_main.c, increment c) — a TWO-RUN test on one
 * persistent OS_ADAPTER_DISK image (see snap-autoload-test.sh):
 *
 *   SELFTEST=snap-save0[:<secs>]  (run 1) — after the guest boots, stamp a marker
 *     into high guest RAM (14 MB, untouched by an idle FreeDOS) and snapshot_save
 *     to slot 0.  That writes /SNAPSHOT/QUICK.SNP into the image's meta FAT;
 *     the script then renames it to SNAPINIT.BIN (the initial-state channel — the
 *     pivot's only auto-load source besides the S4 slot).  Slot 0 here is just a
 *     scratch producer; vmm_main no longer auto-loads slot 0.
 *   SELFTEST=snap-autoload[:<secs>]  (run 2, same image, no save) — vmm_main's
 *     boot auto-load finds SNAPINIT.BIN and resumes BEFORE the guest runs; this
 *     tick confirms snapshot_load_occurred() AND that the marker is back in RAM
 *     (so it was a real restore, not a cold boot) AND the guest is live (RUNNING).
 *
 * The 16-byte marker page 0xE00 = 14 MB is within the 16 MB default guest RAM,
 * above the 1 MB DOS+HMA region, and not in the XMS pool DOS writes at idle. */
#define SNAP_AUTOLOAD_MARK "AUTOLOAD-MARKER!"   /* 16 bytes incl. no NUL needed */
#define SNAP_AUTOLOAD_PAGE 0xE00u               /* 14 MB */

static void snap_save_slot0_tick(void *a, UINT64 sched)
{
    (void)sched;
    (void)a;
    static int done = 0;
    if (done) return;
    done = 1;
    if (!guest_pages || !guest_pages[SNAP_AUTOLOAD_PAGE]) {
        printf("[snap-save] FAIL — no guest RAM page @14MB\n");
        fflush(stdout);
        return;
    }
    memcpy(guest_pages[SNAP_AUTOLOAD_PAGE], SNAP_AUTOLOAD_MARK, 16);
    EFI_STATUS s = snapshot_save(0);
    printf("[snap-save] marker @14MB + snapshot_save(0) = 0x%llx -> %s\n",
           (unsigned long long)s,
           s == EFI_SUCCESS ? "SAVED slot 0 (re-run to exercise the boot auto-load)"
                            : "FAIL");
    fflush(stdout);
}

static void snap_autoload_check_tick(void *a, UINT64 sched)
{
    (void)sched;
    (void)a;
    static int done = 0;
    if (done) return;
    done = 1;
    int occurred  = (int)snapshot_load_occurred();
    int marker_ok = guest_pages && guest_pages[SNAP_AUTOLOAD_PAGE] &&
                    memcmp(guest_pages[SNAP_AUTOLOAD_PAGE], SNAP_AUTOLOAD_MARK, 16) == 0;
    int alive     = (ui_mode() == UI_MODE_RUNNING);
    printf("[snap-autoload] load_occurred=%d marker@14MB=%d guest_alive(RUNNING)=%d\n",
           occurred, marker_ok, alive);
    if (occurred && marker_ok && alive)
        printf("[snap-autoload] PASS — vmm_main boot auto-load restored the "
               "initial-state snapshot (RAM marker present + guest live), no cold boot\n");
    else
        printf("[snap-autoload] FAIL — occurred=%d marker=%d alive=%d\n",
               occurred, marker_ok, alive);
    fflush(stdout);
}

/* SELFTEST=snapui[:<secs>] (starts in pre-VM Setup — forced automatically): drive Setup → Tools →
 * "Snapshots" → "Manage Snapshots" → confirm the Snapshot UI
 * (ui_snapshot.c, increment b) enters (mode SNAPSHOT) + renders the slot list,
 * then Esc back out.  (Save/load through the UI runs the engine inline; we proved
 * the engine + worker-thread-while-paused separately.) */
static void snapui_selftest_tick(void *a, UINT64 sched)
{
    (void)sched;
    (void)a;
    static int done = 0;
    if (done) return;
    done = 1;

    if (ui_mode() != UI_MODE_SETUP) {
        printf("[snapui-selftest] not in SETUP (mode=%d) — abort\n", (int)ui_mode());
        fflush(stdout);
        return;
    }
    printf("[snapui-selftest] navigating Tools→Snapshots→Manage Snapshots\n");
    fflush(stdout);
    for (int i = 0; i < 4; i++) inject_key(0x0F);   /* Tab → Tools tab */
    for (int i = 0; i < 6; i++) inject_key(0x0148); /* ↑ pin to Diagnostics (top selectable) */
    inject_key(0x0150);                             /* ↓ → "Snapshots" */
    inject_key(0x1C);                               /* Enter → that page */
    for (int i = 0; i < 4; i++) inject_key(0x0148); /* ↑ pin to "Manage Snapshots" */
    inject_key(0x1C);                               /* Enter → Snapshot UI */
    usleep(250000);

    int m = (int)ui_mode();
    UINT64 px = hyp_surface_nonzero();
    int rendered = (m == UI_MODE_SNAPSHOT && px > 0);
    printf("[snapui-selftest] mode = %d (5=SNAPSHOT); hypervisor_surface non-zero px = %llu -> %s\n",
           m, (unsigned long long)px, rendered ? "SNAPSHOT UI RENDERED" : "NOT IN SNAPSHOT");

    if (rendered) selftest_dump("snapui");

    inject_key(0x01); inject_key(0x01); inject_key(0x01); inject_key(0x01);  /* Esc out */
    usleep(150000);
    int m2 = (int)ui_mode();
    printf("[snapui-selftest] after Esc: mode = %d (1=RUNNING) -> %s\n",
           m2, m2 == UI_MODE_RUNNING ? "EXITED TO GUEST" : "(still in UI)");
    if (rendered && m2 == UI_MODE_RUNNING)
        printf("[snapui-selftest] PASS — Snapshot UI entered, rendered, and exited\n");
    else
        printf("[snapui-selftest] FAIL — rendered=%d mode_after=%d\n", rendered, m2);
    fflush(stdout);
}

/* SELFTEST=shot[:<secs>]: screenshot capture engine round-trip on KVM.  Runs
 * as a one-shot post-boot tick (NOT inline at init like the snapshot selfcheck) —
 * the capture reads the ACTIVE surface, which is empty until the guest has
 * rendered into guest_surface, so it must fire after FreeDOS has painted.
 *
 * Proves the full path the way the product uses it (capture while the guest
 * RUNS — design allows 1-frame tearing, no pause): active surface → 24bpp pack →
 * png_encode_rgb (+ tEXt metadata) → meta_write_file into \SCREENSHOT\, then the
 * file is read back from the meta FAT and png_decode_rgb'd, confirming the
 * encoded dimensions + tEXt survive and the decoded image is non-empty.  This is
 * the LodePNG encode→write→read→decode round-trip; pixel-exact compare is
 * deliberately avoided (the running guest may have re-painted = tearing). */
static struct {
    int  got_dim, got_hash;
    char dim[24], hash[16];
} g_shot_texts;

static void shot_text_cb(void *ctx, const char *key, const char *value)
{
    (void)ctx;
    if (!strcmp(key, "Dimensions")) {
        snprintf(g_shot_texts.dim, sizeof(g_shot_texts.dim), "%s", value);
        g_shot_texts.got_dim = 1;
    } else if (!strcmp(key, "BuildHash")) {
        snprintf(g_shot_texts.hash, sizeof(g_shot_texts.hash), "%s", value);
        g_shot_texts.got_hash = 1;
    }
}

static void shot_selfcheck_tick(void *a, UINT64 sched)
{
    (void)sched;
    (void)a;
    static int done = 0;
    if (done) return;
    done = 1;

    /* Dimensions the live capture source reports (RUNNING → guest_surface). */
    surface_t *src = (ui_mode() == UI_MODE_RUNNING || ui_mode() == UI_MODE_ACTIVE ||
                      ui_mode() == UI_MODE_PAUSED_NO_UI) ? &guest_surface
                                                         : &hypervisor_surface;
    UINT32 sw = src->used.w, sh = src->used.h;

    char path[SCREENSHOT_PATH_MAX] = {0};
    EFI_STATUS cs = screenshot_capture(path, sizeof(path));
    if (cs != EFI_SUCCESS) {
        printf("[shot-selfcheck] FAIL — screenshot_capture = 0x%llx (surface %ux%u)\n",
               (unsigned long long)cs, sw, sh);
        fflush(stdout);
        return;
    }
    int on_disk = (int)meta_file_exists(path);

    /* Read the captured file back out of the meta FAT (whole-file helper —
     * 16 MB cap dwarfs any screenshot PNG). */
    const UINTN cap = 16ULL << 20;
    UINT8 *raw = malloc(cap);
    UINTN  rd  = 0;
    EFI_STATUS rs = raw ? meta_read_file(path, raw, cap, &rd) : EFI_OUT_OF_RESOURCES;
    UINT64 fsz = rd;

    /* Decode the PNG bytes + collect the tEXt metadata. */
    memset(&g_shot_texts, 0, sizeof(g_shot_texts));
    void *rgb = NULL; UINT32 dw = 0, dh = 0;
    png_release();
    EFI_STATUS ds = (rs == EFI_SUCCESS && rd > 0)
                  ? png_decode_rgb(raw, (UINTN)rd, &rgb, &dw, &dh, shot_text_cb, NULL)
                  : EFI_ABORTED;

    /* The decoded image must be non-empty (proves real pixels round-tripped). */
    UINT64 nonzero = 0;
    if (ds == EFI_SUCCESS && rgb) {
        const UINT8 *p = rgb;
        for (UINT64 i = 0; i < (UINT64)dw * dh * 3; i++) if (p[i]) { nonzero = 1; break; }
    }
    int dim_ok = (ds == EFI_SUCCESS && dw == sw && dh == sh);

    char want_dim[24];
    snprintf(want_dim, sizeof(want_dim), "%ux%u", sw, sh);
    int text_ok = g_shot_texts.got_dim && g_shot_texts.got_hash &&
                  !strcmp(g_shot_texts.dim, want_dim);

    printf("[shot-selfcheck] %s | capture=0x%llx (%lluB) on_disk=%d | decode=0x%llx %ux%u "
           "(want %ux%u) nonzero=%llu | tEXt dim=\"%s\" hash=\"%s\"\n",
           path, (unsigned long long)cs, (unsigned long long)fsz, on_disk,
           (unsigned long long)ds, dw, dh, sw, sh, (unsigned long long)nonzero,
           g_shot_texts.got_dim ? g_shot_texts.dim : "(none)",
           g_shot_texts.got_hash ? g_shot_texts.hash : "(none)");
    if (on_disk && ds == EFI_SUCCESS && dim_ok && nonzero && text_ok)
        printf("[shot-selfcheck] PASS — capture → PNG+tEXt → meta write → read → decode "
               "round-trip on KVM\n");
    else
        printf("[shot-selfcheck] FAIL — on_disk=%d decode=%d dim_ok=%d nonzero=%d text_ok=%d\n",
               on_disk, ds == EFI_SUCCESS, dim_ok, (int)nonzero, text_ok);

    png_release();
    free(raw);
    fflush(stdout);
}

/* SELFTEST=gallery[:<secs>]: screenshot gallery UI round-trip (screenshot increment
 * b).  Unlike the Snapshot UI (whose deep Setup→Tools→Manage-Snapshots menu nav is
 * flaky), the gallery has a direct-open public API (ui_request_screenshot_gallery_
 * open — the hotkey/Tools dispatch target), so this drives the REAL gallery without
 * the flaky menu walk.  First capture one screenshot so \SCREENSHOT\ is non-empty
 * (the gallery then enumerates it + decodes its thumbnail), open the gallery,
 * confirm it entered UI_MODE_SCREENSHOT and painted the hypervisor surface, then
 * Esc back to the guest. */
static void shot_gallery_tick(void *a, UINT64 sched)
{
    (void)sched;
    (void)a;
    static int done = 0;
    if (done) return;
    done = 1;

    /* Seed the gallery with at least one entry. */
    char path[SCREENSHOT_PATH_MAX] = {0};
    EFI_STATUS cs = screenshot_capture(path, sizeof(path));

    if (ui_mode() != UI_MODE_RUNNING) {
        printf("[shot-gallery] not RUNNING (mode=%d) — abort\n", (int)ui_mode());
        fflush(stdout);
        return;
    }
    ui_request_screenshot_gallery_open();
    usleep(300000);                                 /* let a few present ticks render */

    int m = (int)ui_mode();
    UINT64 px = hyp_surface_nonzero();
    int rendered = (m == UI_MODE_SCREENSHOT && px > 0);
    printf("[shot-gallery] seed capture=0x%llx (%s) | mode=%d (9=SCREENSHOT) "
           "hyp non-zero px=%llu -> %s\n",
           (unsigned long long)cs, path[0] ? path : "(none)", m,
           (unsigned long long)px, rendered ? "GALLERY RENDERED" : "NOT IN GALLERY");

    ui_toggle();                                    /* hotkey in SCREENSHOT = back to prev */
    usleep(150000);
    int m2 = (int)ui_mode();
    printf("[shot-gallery] after exit: mode=%d (1=RUNNING) -> %s\n",
           m2, m2 == UI_MODE_RUNNING ? "EXITED TO GUEST" : "(still in UI)");
    if (cs == EFI_SUCCESS && rendered && m2 == UI_MODE_RUNNING)
        printf("[shot-gallery] PASS — gallery entered, enumerated + rendered \\SCREENSHOT\\, "
               "and exited\n");
    else
        printf("[shot-gallery] FAIL — capture=%d rendered=%d mode_after=%d\n",
               cs == EFI_SUCCESS, rendered, m2);
    fflush(stdout);
}

/* SELFTEST=net[:<secs>]: SLIRP user-mode net backend round-trip (net increment
 * 2).  Verifies the host backend in isolation — without needing a guest DOS packet
 * driver + TCP/IP stack — by injecting a raw ARP request through host_net_tx (the
 * same seam ne2k.c uses when the guest transmits) for the SLIRP virtual gateway
 * 10.0.2.2, then draining host_net_poll for the gateway's ARP reply.  This drives
 * the whole backend: host_net_tx → g_tx ring → slirp_input (slirp thread) → SLIRP
 * ARP responder → send_packet → g_rx ring → host_net_poll. */
static void net_selfcheck_tick(void *a, UINT64 sched)
{
    (void)sched;
    (void)a;
    static int done = 0;
    if (done) return;
    done = 1;

    if (!host_net_available()) {
        printf("[net-selfcheck] FAIL — host_net not available (SLIRP init?)\n");
        fflush(stdout);
        return;
    }

    /* ARP request: who-has 10.0.2.2, tell 10.0.2.15 (the SLIRP DHCP address). */
    static const UINT8 arp[42] = {
        0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,             /* eth dst broadcast */
        0x52,0x54,0x00,0x12,0x34,0x56,             /* eth src = guest MAC */
        0x08,0x06,                                 /* ethertype ARP */
        0x00,0x01, 0x08,0x00, 0x06,0x04, 0x00,0x01,/* htype/ptype/hlen/plen/op=req */
        0x52,0x54,0x00,0x12,0x34,0x56,             /* SHA = guest MAC */
        0x0A,0x00,0x02,0x0F,                       /* SPA = 10.0.2.15 */
        0x00,0x00,0x00,0x00,0x00,0x00,             /* THA = 0 */
        0x0A,0x00,0x02,0x02,                       /* TPA = 10.0.2.2 (gateway) */
    };

    BOOLEAN sent = host_net_tx(arp, sizeof arp);

    int reply = 0;
    UINT8 rx[1600];
    for (int i = 0; i < 50 && !reply; i++) {
        usleep(10000);                             /* let the slirp thread respond */
        UINTN rxlen = sizeof rx;
        while (host_net_poll(rx, &rxlen)) {
            if (rxlen >= 42 && rx[12] == 0x08 && rx[13] == 0x06 &&  /* ARP */
                rx[20] == 0x00 && rx[21] == 0x02 &&                  /* op = reply */
                rx[28] == 0x0A && rx[29] == 0x00 &&
                rx[30] == 0x02 && rx[31] == 0x02) {                 /* SPA = 10.0.2.2 */
                reply = 1;
                printf("[net-selfcheck] ARP reply: 10.0.2.2 is-at "
                       "%02x:%02x:%02x:%02x:%02x:%02x\n",
                       rx[22], rx[23], rx[24], rx[25], rx[26], rx[27]);
                break;
            }
            rxlen = sizeof rx;
        }
    }

    printf("[net-selfcheck] tx=%d gateway_arp_reply=%d\n", (int)sent, reply);
    if (sent && reply)
        printf("[net-selfcheck] PASS — SLIRP user-mode net round-trip "
               "(guest ARP → gateway reply)\n");
    else
        printf("[net-selfcheck] FAIL — sent=%d reply=%d\n", (int)sent, reply);
    fflush(stdout);
}

/* SELFTEST=reset[:<secs>]: power-management SOFT reset (power increment 1).  After
 * the guest boots, request a SOFT reset (exactly what the 0xCF9 RCPU=0 / 8042
 * 0xFE handlers call from a guest OUT — the port path itself is already proven,
 * and driving it from this worker thread is the same latch the guest sets).  The
 * run loop surfaces it between VMEXITs → vcpu_session consumes it → vc_do_reset →
 * reset_cpu re-points CS:IP at the reset vector → SeaBIOS re-POSTs.  Observe a
 * SECOND "SeaBIOS (version" banner = the soft reboot took. */
static void reset_test_tick(void *a, UINT64 sched)
{
    (void)sched;
    (void)a;
    static int done = 0;
    if (done) return;
    done = 1;
    /* host_reset_warm re-execs the process (environ preserved), so without a
     * marker this would reboot forever.  Set one BEFORE the reset so the
     * re-booted instance's tick sees it and stands down — proving the reboot
     * was a real fresh process (a new POST), then letting it run to completion. */
    if (getenv("OS_ADAPTER_RESET_DONE")) {
        printf("[reset-test] post-reboot instance is live (fresh POST) — standing down\n");
        fflush(stdout);
        return;
    }
    setenv("OS_ADAPTER_RESET_DONE", "1", 1);
    printf("[reset-test] requesting SOFT reset (guest reboot, e.g. Ctrl-Alt-Del / 0xFE)\n");
    fflush(stdout);
    vm_request_reset(VM_RESET_SOFT);
}

/* SELFTEST=pwrbtn[:<secs>]: host power-button → guest forward (R-PM-3).  Simulates
 * the host source (what host_evdev's KEY_POWER handler calls when the physical
 * power button is pressed) by calling piix4_acpi_pwrbtn_press() directly — the
 * evdev source itself is the already-proven generic key path, only the KEY_POWER
 * routing is new.  Under FreeDOS (no ACPI OS → SCI_EN=0) the guest model takes the
 * legacy branch → host_power_off → the VMM exits ("emulated machine powered off"),
 * exactly like an ATX PC with a non-ACPI OS.  (An ACPI guest would instead get the
 * SCI and show its shutdown dialog, with the 4 s PWRBTN# override as fallback.) */
static void pwrbtn_test_tick(void *a, UINT64 sched)
{
    (void)sched;
    (void)a;
    static int done = 0;
    if (done) return;
    done = 1;
    printf("[pwrbtn-test] simulating host power-button press → guest ACPI PWRBTN#\n");
    fflush(stdout);
    piix4_acpi_pwrbtn_press();   /* SCI_EN=0 under DOS → host_power_off (exits) */
    printf("[pwrbtn-test] returned from pwrbtn_press — guest was ACPI-enabled (SCI raised, no power-off)\n");
    fflush(stdout);
}

/* Rolling substring matcher: advance `*pos` over `needle` as chars arrive. */
static int match_feed(const char *needle, unsigned *pos, char c)
{
    if (c == needle[*pos]) {
        if (needle[++(*pos)] == '\0') { *pos = 0; return 1; }
    } else {
        *pos = (c == needle[0]) ? 1 : 0;
    }
    return 0;
}

/* ★§log-ring (DESIGN-JIT-RING0 §4 B3) — COM1 싱크(stdout)를 «링 + 밖 스레드» 로.
 *   JIT 는 링 0 VM 안에서 돈다 — 거기서 write(1) 를 부르면 시스템콜이 밖으로 넘어가 VM exit 이 된다.  stdout 은 와치독 _exit 때문에
 *   버퍼 없음이라 글자 하나 = exit 하나였다.  이제 생산자(아래 dbg_putc — 늘 g_log_lock 안이라 한 번에 하나)는 프로세스 메모리 링에
 *   바이트만 넣고(VM 은 GVA = HVA 거울이라 같은 메모리), 밖의 보통 스레드가 1 ms 마다 write(1) 로 비운다.
 *   · 꽉 차면 생산자가 그 자리에서 비운다 (그때만 시스템콜 — 잃지 않는다).
 *   · 끝나는 길(atexit · 와치독 · 크래시 처리기 · dbg_putc 의 _exit)은 `log_ring_drain_sync` 로 남은 몫을 먼저 내보낸다.
 *   · serial 을 안 거치는 직접 printf 는 링보다 먼저 나갈 수 있다 (최대 ~1 ms 안의 순서). */
#define LOG_RING_SZ (4u << 20)
static char g_lr_buf[LOG_RING_SZ];
static volatile UINT64 g_lr_head, g_lr_tail;           /* head: 생산자 · tail: 비우는 쪽 (단조 증가, 나머지로 자리) */
static pthread_mutex_t g_lr_drain = PTHREAD_MUTEX_INITIALIZER;
static int g_lr_thread_on;
static void log_ring_drain_locked(void)
{
    UINT64 t = g_lr_tail, h = __atomic_load_n(&g_lr_head, __ATOMIC_ACQUIRE);
    while (t < h) {
        const UINT32 off = (UINT32)(t % LOG_RING_SZ);
        UINT64 n = h - t;
        if (n > LOG_RING_SZ - off) n = LOG_RING_SZ - off;
        const ssize_t w = write(1, g_lr_buf + off, (size_t)n);
        if (w <= 0) { if (w < 0 && errno == EINTR) continue; t = h; break; }   /* 못 쓰면 버린다 (닫힌 stdout) */
        t += (UINT64)w;
    }
    __atomic_store_n(&g_lr_tail, t, __ATOMIC_RELEASE);
}
/* 끝나는 길에서 — 시그널 문맥에서도 부른다: 비우는 스레드가 잡고 있으면 잠깐 기다리고, 그래도 못 잡으면 잠금 없이 비운다 (마지막 수단). */
void log_ring_drain_sync(void)
{
    for (int i = 0; i < 200; i++) {
        if (pthread_mutex_trylock(&g_lr_drain) == 0) { log_ring_drain_locked(); pthread_mutex_unlock(&g_lr_drain); return; }
        struct timespec ts = { 0, 250000 }; nanosleep(&ts, NULL);
    }
    log_ring_drain_locked();
}
static void *log_ring_thread(void *arg)
{
    (void)arg;
    for (;;) {
        struct timespec ts = { 0, 1000000 }; nanosleep(&ts, NULL);
        if (g_lr_tail == __atomic_load_n(&g_lr_head, __ATOMIC_ACQUIRE)) continue;
        pthread_mutex_lock(&g_lr_drain); log_ring_drain_locked(); pthread_mutex_unlock(&g_lr_drain);
    }
    return NULL;
}
static void log_ring_start(void)
{
    pthread_t th;
    if (g_lr_thread_on) return;
    if (pthread_create(&th, NULL, log_ring_thread, NULL) == 0) { pthread_detach(th); g_lr_thread_on = 1; }
    atexit(log_ring_drain_sync);
}
static void log_ring_put(char c)
{
    if (!g_lr_thread_on) { (void)!write(1, &c, 1); return; }          /* 스레드 전 (아주 이른 줄) — 옛 길 */
    UINT64 h = g_lr_head;
    if (h - __atomic_load_n(&g_lr_tail, __ATOMIC_ACQUIRE) >= LOG_RING_SZ) {   /* 꽉 찼다 — 그 자리에서 비운다 */
        pthread_mutex_lock(&g_lr_drain); log_ring_drain_locked(); pthread_mutex_unlock(&g_lr_drain);
    }
    g_lr_buf[h % LOG_RING_SZ] = c;
    __atomic_store_n(&g_lr_head, h + 1, __ATOMIC_RELEASE);
}
static void log_ring_puts(const char *s) { while (*s) log_ring_put(*s++); }
/* A boot sector has been started (§usb-auto): SeaBIOS says so; under another BIOS the JIT sees the code at 0x7C00. */
static volatile sig_atomic_t g_boot_code_ran;
void vmm_boot_code_ran(void)    { g_boot_code_ran = 1; }
int  vmm_guest_os_started(void) { return g_saw_bootjump || g_boot_code_ran; }

static void dbg_putc(char c)
{
    static unsigned p_banner, p_pci, p_boot, p_diskboot;
    log_ring_put(c);
    if (match_feed("SeaBIOS", &p_banner, c)) g_saw_seabios = 1;
    if (match_feed("PCI: init", &p_pci, c))  g_saw_pci_init = 1;

    /* "Booting from 0000:7c00" = SeaBIOS loaded a boot sector to 0000:7c00 and
     * jumped to it.  ★It does NOT say WHICH device that sector came from — SeaBIOS
     * prints the identical line for a hard-disk MBR, an El Torito CD boot image and
     * a floppy boot sector alike.  The preceding "Booting from <Hard Disk|DVD/CD|
     * Floppy>..." line is the only device attribution, and it is SeaBIOS's, not
     * ours.  (This message used to assert "the MBR boot sector @ LBA 0 from the
     * virtual disk"; on 2026-08-03 that wording sent a Win95 CD-boot investigation
     * down a wrong path — the CD had booted fine and its own menu chain-loaded the
     * HDD.  Do not re-add a device claim here.)
     *
     * It also does NOT say any OS then loads: a blank install-target disk reaches
     * here too and its (empty) boot code just crashes.  Whatever boot code runs
     * writes to VGA, not the debug port, so the watchdog is the normal terminator;
     * verifying the result visually is the caller's job. */
    if (match_feed("Booting from 0000:7c00", &p_diskboot, c)) {
        g_saw_bootjump = 1;
        log_ring_puts("\n[boot] SeaBIOS loaded a boot sector to 0000:7c00 and jumped to it "
               "— guest boot code now runs.  Which device it came from is the "
               "preceding \"Booting from ...\" line, not this one.\n");
    }

    /* "No bootable device" = boot order exhausted.  With no disk attached this is
     * the correct POST-complete result (PASS); with a disk attached it means the
     * disk did NOT boot (FAIL) — let the verdict report it. */
    if (match_feed("No bootable device", &p_boot, c)) {
        g_saw_boot = 1;
        if (!g_disk_attached) {
            log_ring_puts("\n[PASS] SeaBIOS completed POST and reached boot-device search on the "
                   "Linux VMM (no disk attached)\n"
                   "RESULT: PASS — SeaBIOS POST runs to completion on src/vmm_main.c via KVM.\n");
            log_ring_drain_sync();
            _exit(0);
        }
    }
}
/* tools/serial.c now links REAL (UI-campaign incr 5: Host Log): it owns
 * serial_putc/print/printf/hex/dec + the 128KB log ring + the per-port filter and
 * COM1/ring sink policy (read from setup_cfg).  The COM1 *hardware* sink routes
 * through the serial_hw_* backend seam (§5.1 serial TRANSFORM); on the dev-box the
 * "COM1" sink is host stdout via dbg_putc (which also drives the SeaBIOS-banner
 * watchdog), and there is no real UART to init.  serial_putc_src(LOG_SRC_402,...)
 * from guest_debug_port still reaches dbg_putc when the sink policy includes COM1
 * (default BOTH), so banner detection keeps working — and the ring now captures
 * the trace for the Host Log viewer. */
void serial_hw_tx(char c) { dbg_putc(c); }
void serial_hw_init(void) {}
static volatile BOOLEAN g_tx_nowhere;
void serial_hw_tx_set_nowhere(BOOLEAN on) { g_tx_nowhere = on; }
BOOLEAN serial_hw_tx_nowhere(void)
{
    if (g_tx_nowhere) return TRUE;
    static int nowhere = -1;
    if (nowhere < 0) {
        char b[4096] = "";
        FILE *f = getenv("OSA_APPLIANCE") ? fopen("/proc/cmdline", "r") : NULL;
        if (f) { b[fread(b, 1, sizeof b - 1, f)] = 0; fclose(f); }
        nowhere = strstr(b, "console=ttynull") != NULL;
    }
    return nowhere != 0;
}

/* Line-assembly lock (serial.h) — always on, unlike the guest-device mutex in
 * dev_lock.c.  Static initializer rather than a constructor: the first trace line
 * can be emitted before any constructor of ours has run, and a lock that starts
 * working late is a lock that lets exactly the early corruption through. */
static pthread_mutex_t g_log_lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;
void serial_log_lock(void)   { pthread_mutex_lock(&g_log_lock); }
void serial_log_unlock(void) { pthread_mutex_unlock(&g_log_lock); }

/* Bulk sink (serial.h §BULK) — class traces to a plain file, the way 86Box does
 * it (`stdlog = plat_fopen(...)`, 86box.c:383).  Armed with LOG_FILE=<path>;
 * unset → returns FALSE and every byte falls back to COM1 exactly as before.
 *
 * ★Under qrun, do NOT set this directly — pass OSA_TRACE_FILE=<host path> instead:
 *   tools/qrun.sh start <ini> DBG_CLASSES=IO OSA_TRACE_FILE=/tmp/io.log
 * run-disk-qemu.sh then hands QEMU a virtio-serial port draining straight into
 * that host file and appliance-init points LOG_FILE at the guest-side node
 * (appliance/appliance-init:265).  No capacity ceiling, and `tail -f` works live.
 *
 * The older advice was LOG_FILE=/meta/IOTRACE.LOG on the META vfat, read back
 * with mtools afterwards.  That still works and an explicit LOG_FILE still
 * wins — but META is far too small for this (see the floor note below), so it is
 * the fallback, not the path to reach for.
 *
 * Buffered, and flushed every FLUSH_EVERY bytes rather than per line: the point
 * of the exercise is to stop paying per byte.  A run killed with SIGKILL can
 * therefore lose up to that much tail — which is why it is 64 KB and not 1 MB.
 *
 * ★The destination has a floor, and it is low.  META is sized for config, CMOS,
 * snapshots and screenshots, not for a trace: measured 2026-08-12, a 248 s run
 * with class IO wrote 124 MB and left `0 bytes free`.  A window matching what the
 * oracle captures (230 MB in 45 s) does not fit at all.  So a full partition is
 * an EXPECTED outcome here, and it must be loud — a trace that stops early while
 * the run keeps going is the exact shape of "the guest hung at line N", which is
 * a wrong conclusion someone will otherwise reach from a truncated file. */
#define BULK_FLUSH_EVERY (64u * 1024u)
static FILE  *g_bulk_log;
static UINT32 g_bulk_unflushed;
static UINT64 g_bulk_written;
static char   g_bulk_buf[BULK_FLUSH_EVERY];

/* ★write(2) 루프로 비운다 — stdio 의 fflush 가 아니라.  virtio-serial 포트는
 * 호스트가 못 따라오면 막히고, 막힌 write 는 VMM 의 신호(타이머 등)에 EINTR 로
 * 깨거나 일부만 쓰고 돌아온다.  stdio 는 그 한 번을 «오류» 로 굳혀 이후 전부를
 * 버린다 — 2026-10-27 Win98 설치 대조에서 22 MB 에서 끊겼다(일반 파일·FIFO 둘 다). */
static int bulk_drain(int fd, const char *p, size_t n)
{
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w > 0) { p += w; n -= (size_t)w; continue; }
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && errno == EAGAIN) { usleep(200); continue; }
        return -1;
    }
    return 0;
}

BOOLEAN serial_hw_bulk_tx(char c)
{
    static int probed, complained;
    if (!probed) {
        probed = 1;
        const char *p = getenv("LOG_FILE");
        if (p && *p) {
            /* fd 만 쓴다 — 버퍼·비우기는 bulk_drain.  ★CLOEXEC: 리셋의 재-exec 가 fd 를 물려주면 새 이미지가
             * 같은 virtio 포트를 못 연다(한 번에 하나) → COM1 로 떨어져 339 줄/초 (2026-10-27 실측). */
            g_bulk_log = fopen(p, "we");
            /* "It opened" is NOT evidence the destination is what was asked for.
             * devtmpfs is writable, so a wrong /dev path does not fail — fopen
             * CREATES a regular file in RAM and every byte succeeds into a place
             * the host can never read (measured 2026-08-13: /dev/vport0p1 with no
             * such port, host file 0 bytes, no error anywhere).  So name what we
             * actually got. */
            const char *kind = "no file";
            struct stat st;
            if (g_bulk_log && fstat(fileno(g_bulk_log), &st) == 0)
                kind = S_ISCHR(st.st_mode) ? "char device — host port"
                     : S_ISREG(st.st_mode) ? "REGULAR FILE"
                     : "other";
            /* Say it on the console, which is where someone looking for the
             * trace will be — silence here reads as "the classes are off". */
            printf("[log] class trace -> %s (%s, %s); console keeps the markers\n",
                   p, g_bulk_log ? "open" : "FAILED, falling back to COM1", kind);
            if (g_bulk_log && S_ISREG(st.st_mode) && p[0] == '/' && p[1] == 'd' &&
                p[2] == 'e' && p[3] == 'v' && p[4] == '/')
                printf("[log] ★ %s is a REGULAR FILE, not a port — the trace is "
                       "landing in the appliance's RAM devtmpfs and the host will "
                       "see nothing.  Check the port name /init stamped.\n", p);
            fflush(stdout);
        }
    }
    if (!g_bulk_log) return FALSE;

    g_bulk_buf[g_bulk_unflushed] = c;
    g_bulk_written++;
    if (++g_bulk_unflushed >= BULK_FLUSH_EVERY) {
        int e = 0;
        if (!complained && bulk_drain(fileno(g_bulk_log), g_bulk_buf, g_bulk_unflushed) != 0)
            e = errno;
        g_bulk_unflushed = 0;
        if (e) {
            complained = 1;
            /* Once, on the console — the trace is the thing that just stopped,
             * so it cannot carry its own bad news. */
            printf("[log] class trace WRITE FAILED after %llu bytes (%s) — the file is "
                   "TRUNCATED from here; it is not the guest that stopped.  "
                   "(META is ~150 MB free; point LOG_FILE somewhere larger "
                   "or narrow the window.)\n", (unsigned long long)g_bulk_written,
                   strerror(e));
            fflush(stdout);
        }
    }
    return TRUE;
}

/* 재-exec 직전 (reset.c) — 남은 버퍼를 내보내고 포트를 놓는다.  새 이미지가 다시 연다. */
void serial_hw_bulk_close(void)
{
    if (!g_bulk_log) return;
    if (g_bulk_unflushed) bulk_drain(fileno(g_bulk_log), g_bulk_buf, g_bulk_unflushed);
    g_bulk_unflushed = 0;
    fclose(g_bulk_log);
    g_bulk_log = NULL;
}

/* ---- link-only stubs (decode/run-loop deps not exercised) ---- */
BOOLEAN x86_decode(const UINT8 *b, BOOLEAN d, void *o) { (void)b; (void)d; (void)o; return FALSE; }
/* guest_himap_read/write now link REAL from src/host/kvm_mem.c (the above-RAM
 * mirror the JIT's mem_read path resolves through — restored from the
 * removed src/vm.c so the SeaBIOS high alias reads real ROM, not zeros). */
/* g_dc_maxline now links REAL from jit.c
 * (decode-cache globals — jit.c Phase-0 port). */
/* _debug_printf_impl / dbg_class_enabled now link REAL from
 * tools/debug/debug_printf.c.  (Was a bring-up link-only stub from 357897f
 * that silently no-op'd ALL debug_printf class logging in the dev-box.) */
/* snapshot_register now links REAL from tools/snapshot.c (snapshot engine). */
/* bsp_kick now links REAL from src/timer_timerfd.c (event-driven vCPU kick). */
void boot_marker(int s) { (void)s; }
void boot_marker_hex(UINT64 v, UINT32 y, UINT32 c) { (void)v; (void)y; (void)c; }
void boot_marker_vmexit(void) {}
/* ui_is_guest_paused now links REAL from src/ui/ui.c (UI-campaign increment 1). */
/* vc_do_reset + vm_reset_pending/consume now link REAL from guest/vm_reset.c
 * (power-management SOFT reset): a guest 0xFE/0xCF9 queues a reset, the run loop
 * surfaces it, and vc_do_reset → reset_cpu re-POSTs from the reset vector. */
BOOLEAN apic_is_bsp(void) { return TRUE; }
/* jit.c + cpuid.c now link REAL (jit.c Phase-0 port): the jit_* and
 * cpuid_handle_exit stubs that were here are gone — jit.o / cpuid.o provide
 * the real definitions. */
BOOLEAN cpbp_try_hit(vcpu_t *v) { (void)v; return FALSE; }
BOOLEAN bp_handle_db(void) { return FALSE; }
/* checkpoint_break — on the pivot the interactive COM2/chk-cmd channel is gone,
 * so the TESTCPU oracle's run mode is armed here from env knobs instead.  The
 * unified TESTCPU .COM issues an iodebug BREAK (outw 0x8A00,0x8AE0) at entry,
 * which lands here (guest_debug_port -> checkpoint_break) right before the first
 * test instruction.  We set what `chk-cmd testcpu-cfg` + `jit-{testmode,
 * markverify}` would have, then return so the COM runs autonomously to stdout:
 *
 *   TEST_ENGINE=<mode>[,opt…]  — parsed at startup (testengine_parse), applied here.
 *     ★대조는 «엔진» 끼리다 (CPU 모델 ≠ 엔진).  엔진은 HV | JIT, 그리고 레그마다 필수다 — 안 적으면 거부한다.
 *     mode  cksum        한 레그를 한 엔진으로 끝까지: `engine=HV` → 이 판의 CPU 모델 = HV_ONLY ·
 *                        `engine=JIT` → JIT_ONLY + test-mode (갭에서 VM 폴백 없이 멈춤)
 *           sweep[:N]    markverify 스윕 (폼마다 케이스 N, 기본 8): `test=` 엔진의 결과를 `ref=` 엔진의 결과와 대조
 *     opts  engine=HV|JIT        (cksum 필수)
 *           test=HV|JIT  ref=HV|JIT   (sweep 필수 — test=JIT 은 라이브 JIT 레그, test=HV 는 HV 재생 레그)
 *           count=N      per-form case count for checksum (0 = engine default)
 *           only=<frag>  run only the forms whose tag contains <frag> (≤ 8 chars)
 *           gap-skip     skip uncovered ops instead of freezing (surfaces every gap)
 *
 * Unset = plain BREAK no-op.  옛 `TESTCPU=` 는 거부한다 (이름과 문법이 바뀌었다). */
enum { TC_NONE = 0, TC_CKSUM, TC_SWEEP };
enum { TE_NONE = -1, TE_HV = 0, TE_JIT = 1 };     /* 값 = vcpu_cpu_t 와 같은 번호 (HV_ONLY 0 · JIT_ONLY 1) */
static int      g_tc_mode;
static int      g_tc_engine = TE_NONE, g_tc_test = TE_NONE, g_tc_ref = TE_NONE;
static unsigned g_tc_count, g_tc_sweep_n = 8;
static char     g_tc_only[16];
static BOOLEAN  g_tc_gap_skip;

/* TEST_ENGINE — one knob for one testcpu run.  Parsed at startup so a typo stops the
 * VMM before the guest runs, instead of silently arming the default leg (which
 * is exactly the wrong-axis result a sweep exists to rule out). */
static void testcpu_bad(const char *what, const char *tok)
{
    fprintf(stderr, "TEST_ENGINE: %s '%s' — expected cksum,engine=HV|JIT | sweep[:N],test=HV|JIT,ref=HV|JIT "
                    "[,count=N][,only=<frag>][,gap-skip]\n",
            what, tok);
    exit(1);
}
static int testengine_eng(const char *v)
{
    if (!strcmp(v, "HV"))  return TE_HV;
    if (!strcmp(v, "JIT")) return TE_JIT;
    testcpu_bad("engine 는 HV | JIT", v);
    return TE_NONE;
}
static void testcpu_parse(void)
{
    static BOOLEAN parsed;                 /* ★한 번만 — `testengine_cpu` 가 CPU 모델을 «일찍» 물으면 (§win0 의 pmm·창 초기화) 거기서 먼저 돈다 */
    if (parsed) return;
    parsed = TRUE;
    if (getenv("TESTCPU"))
        testcpu_bad("TESTCPU 는 TEST_ENGINE 으로 바뀌었다 (엔진 필수)", getenv("TESTCPU"));
    if (getenv("TESTENGINE"))
        testcpu_bad("TESTENGINE 은 TEST_ENGINE 으로 바뀌었다", getenv("TESTENGINE"));
    const char *e = getenv("TEST_ENGINE");
    if (!e || !*e) return;
    extern int g_mv_src, g_mv_dst;     /* markverify.c: MV_ENG_LIVE=0 HV=1 JIT=2 */
    char buf[160];
    snprintf(buf, sizeof buf, "%s", e);
    char *save = NULL;
    for (char *tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        if (!g_tc_mode) {
            if      (!strcmp(tok, "cksum"))     g_tc_mode = TC_CKSUM;
            else if (!strcmp(tok, "sweep"))     g_tc_mode = TC_SWEEP;
            else if (!strncmp(tok, "sweep:", 6) && tok[6]) {
                g_tc_mode = TC_SWEEP; g_tc_sweep_n = (unsigned)strtoul(tok + 6, NULL, 0);
            } else testcpu_bad("unknown mode", tok);
            continue;
        }
        if      (!strncmp(tok, "count=", 6)) g_tc_count = (unsigned)strtoul(tok + 6, NULL, 0);
        else if (!strncmp(tok, "only=", 5))  snprintf(g_tc_only, sizeof g_tc_only, "%s", tok + 5);
        else if (!strcmp(tok, "gap-skip"))   g_tc_gap_skip = TRUE;
        else if (!strncmp(tok, "engine=", 7)) g_tc_engine = testengine_eng(tok + 7);
        else if (!strncmp(tok, "test=", 5))   g_tc_test   = testengine_eng(tok + 5);
        else if (!strncmp(tok, "ref=", 4))    g_tc_ref    = testengine_eng(tok + 4);
        else testcpu_bad("unknown option", tok);
    }
    if (g_tc_mode == TC_CKSUM) {
        if (g_tc_engine == TE_NONE) testcpu_bad("cksum 은 engine=HV|JIT 필수", e);
        if (g_tc_test != TE_NONE || g_tc_ref != TE_NONE) testcpu_bad("cksum 은 test=/ref= 가 아니라 engine=", e);
    } else if (g_tc_mode == TC_SWEEP) {
        if (g_tc_test == TE_NONE || g_tc_ref == TE_NONE) testcpu_bad("sweep 은 test=HV|JIT 와 ref=HV|JIT 필수", e);
        if (g_tc_engine != TE_NONE) testcpu_bad("sweep 은 engine= 가 아니라 test=/ref=", e);
        g_mv_src = (g_tc_test == TE_JIT) ? 0 /* LIVE — 라이브 JIT 레그 */ : 1 /* HV 재생 */;
        g_mv_dst = (g_tc_ref  == TE_JIT) ? 2 : 1;
    }
    printf("[testcpu] TEST_ENGINE=%s\n", e);
}
/* vcpu_cpu_select 가 묻는다: 이 판이 요구하는 CPU 모델 (-1 = TEST_ENGINE 없음).  cksum 은 레그의 엔진 그대로 ·
 * sweep 은 라이브 레그가 JIT 이라 JIT_ONLY. */
int testengine_cpu(void)
{
    testcpu_parse();                       /* 일찍 물을 수 있다 — 파싱은 한 번 */
    if (g_tc_mode == TC_CKSUM) return g_tc_engine;
    if (g_tc_mode == TC_SWEEP) return TE_JIT;
    return -1;
}

void    checkpoint_break(void)
{
    /* ★ARM ONCE.  The COM issues its iodebug BREAK exactly once, at entry; every
     * OTHER call into here is a debug PARK (a breakpoint hit, a cpbp hit, the
     * jit-gap FREEZE loop in run.c, the pre-first-VMRUN break).  Re-arming on
     * those is wrong twice over:
     *
     *   · it RESETS THE ORACLE.  jit_set_markverify(1) zeroes mv_ncase/mv_nmis
     *     and clears g_e9_region — so the START/END marker toggle desyncs and the
     *     "[markverify] N cases..." progress never reaches its first 100.
     *   · it FLOODS THE LOG.  run.c's uncovered-op freeze is `for (;;)
     *     checkpoint_break();`, so one gap printed "[BRK] testcpu sweep armed"
     *     tens of thousands of times per second: measured 2026-08-27 at 87,564
     *     lines / 101 MB before the runaway guard, and the handoff records the
     *     same defect eating 20 GB on tcpupriv.  The reader then sees a wall of
     *     arming lines with no hint that ONE gap caused it.
     *
     * The mode knobs are read once, at that first BREAK, which is exactly when
     * the COM asks for them. */
    static int armed = 0;
    if (armed) return;
    armed = 1;
    /* ★only=<태그 조각> — 그 조각을 품은 폼만 돌린다 (최대 8 자).
     * 슬라이스 하나를 볼 때 177 폼을 다 돌 이유가 없다. */
    if (g_tc_only[0]) {
        dbg_set_testcpu_only(g_tc_only);
        fprintf(stderr, "[BRK] testcpu form filter = \"%s\"\n", g_tc_only);
    }
    /* gap-skip: skip uncovered ops (form fails) + continue instead of freezing —
     * surfaces every gap in one bring-up pass (see jit_set_gap_skip). */
    if (g_tc_gap_skip) jit_set_gap_skip(1);
    if (g_tc_mode == TC_SWEEP) {
        unsigned n = g_tc_sweep_n;
        dbg_set_testcpu_cfg((UINT16)((1u << 15) | (n & 0x7FFFu)));
        jit_set_markverify(1);
        fprintf(stderr, "[BRK] testengine sweep armed count=%u test=%s ref=%s\n", n,
                g_tc_test == TE_JIT ? "JIT" : "HV", g_tc_ref == TE_JIT ? "JIT" : "HV");
        serial_printf("[exec-mode] TEST_ENGINE sweep — test=%a ref=%a (markverify)\n",
                      g_tc_test == TE_JIT ? "JIT" : "HV", g_tc_ref == TE_JIT ? "JIT" : "HV");
    } else if (g_tc_mode == TC_CKSUM) {
        unsigned n = g_tc_count;
        dbg_set_testcpu_cfg((UINT16)(n & 0x7FFFu));   /* bit15=0 = checksum */
        if (g_tc_engine == TE_JIT)
            jit_set_test_mode(1);                  /* JIT 엔진만 — 갭에서 VM 폴백 없이 멈춘다 */
        fprintf(stderr, "[BRK] testengine cksum engine=%s armed count=%u\n",
                g_tc_engine == TE_JIT ? "JIT" : "HV", n);
        serial_printf("[exec-mode] TEST_ENGINE cksum — engine=%a\n", g_tc_engine == TE_JIT ? "JIT (test-mode)" : "HV");
    }
}
/* host_reset_warm / host_reset_cold now link REAL from src/host/reset.c
 * (power-management reset: re-exec the VMM = the pivot's "re-run the app"). */
/* meta_log_flush now links REAL from src/fs/meta.c (B-meta). */
/* perf_record_* now link REAL from src/tools/perf_counter.c.  They were empty
 * stubs here, which is why "the guest is slow on the VM path" could only ever
 * be argued: the counters, the per-port buckets and the ns/exit report all
 * existed and none of them was reachable.  The real ones are inert until
 * KVM_PERF=1 sets perf_enabled (jit.c env block), so production is unchanged. */

/* ========================= the three boot seams =========================== */

/* SeaBIOS boots from the architectural reset vector (CS base 0xF0000, IP 0xFFF0
 * -> linear 0xFFFF0, the low ROM shadow bios_init maps). */
vmm_entry_t vmm_guest_entry(void)
{
    return (vmm_entry_t){ .cs_sel = 0xF000, .cs_base = 0xF0000, .ip = 0xFFF0 };
}

void vmm_load_guest(void *ram, UINTN size)
{
    (void)ram;   /* readied by host_kvm_mem; this hook only sanity-checks */
    /* Sanity (phase-4.1 carry-over): the host_kvm_mem backend + the machine's own host bridge ran (vmm_main does both
     * before this hook).  The bridge follows the machine: i440FX 1237h (1997) · i845 MCH 1A30h (2002) · none on the
     * ISA/VLB 486 board (no configuration space — 00:00.0 must be absent). */
    pci_device_t *fx = pci_find_device(0, 0, 0);
    UINT16 vid = fx ? pci_cfg_read16(fx->config, 0x00) : 0;
    UINT16 did = fx ? pci_cfg_read16(fx->config, 0x02) : 0;
    BOOLEAN mem_ok = guest_mem_base && guest_pages &&
        guest_pages[0xF0] == guest_mem_base + 0xF0 * GUEST_PAGE_SIZE;
    const machine_def_t *mc = machine_get();
    const BOOLEAN pci_bus = mc->bus == MACHINE_BUS_PCI;
    const UINT16 want_did = !pci_bus ? 0 : (mc->chipset == MACHINE_CHIPSET_I845_ICH2) ? 0x1A30 : 0x1237;
    const char *want_nm   = !pci_bus ? "no PCI (ISA/VLB)" : (mc->chipset == MACHINE_CHIPSET_I845_ICH2) ? "i845 MCH" : "i440fx";
    const BOOLEAN br_ok = pci_bus ? (fx && vid == 0x8086 && did == want_did) : (fx == NULL);
    printf("  [%s] memory model live; %s · PCI 00:00.0=%04x:%04x (machine %s)\n",
           (mem_ok && br_ok) ? "PASS" : "FAIL", want_nm, vid, did, mc->name);
    (void)size;

    /* Load the system BIOS ROM (copy blob, map low shadow + high alias). */
    bios_init();
    /* i440fx_init ran BEFORE this and captured each PAM region's ROM backing
     * from guest_pages[] — i.e. the pre-BIOS (zeroed) pages.  bios_init has now
     * remapped 0xE0000-0xFFFFF to the ROM image, so those captures are stale and
     * must be retaken; that is exactly what this function exists for (see its
     * comment), and it was never being called.
     *
     * Only the JIT notices: native reads of a read-enabled PAM region go
     * straight through the EPT, while the JIT routes them to
     * pam_mmio_read_byte, which serves rom_hpa.  With a stale capture that path
     * returns ZEROS for the whole F segment, so any BIOS that reads its own
     * CS-relative tables gets nothing.  Found 2026-08-04 running a period Award
     * ROM: it spun forever in the CPU-identification table walk at f000:fbed
     * because every table entry read back as {0,0,0} and never matched — while
     * the ROM file's first entry is {0086, 0000, ffff}, which matches anything. */
    shadow_recapture_rom_backing();
    printf("  [..] SeaBIOS ROM loaded; entering POST at F000:FFF0\n");
    fflush(stdout);
}

/* phase-4 increment 4.7c: attach a host block device and build the guest disk
 * topology so SeaBIOS finds a boot device.  Path from $OS_ADAPTER_DISK (a loop
 * device /dev/loopN, or an image file — same raw-sector backend) = our boot disk
 * (ESP + META).  Sequence: register host disks -> topology -> emu_disks (guest
 * disks = image files / passthrough, DESIGN-GUEST-DISK.md) -> wire to the IDE
 * controller. */
struct host_disk_t_tag;
struct host_disk_t_tag *host_disk_register_blockdev(const char *path);
void       host_disk_enumerate_kernel(void);   /* §5.1 host_disk enum (kernel sysfs) */
void       host_disk_set_boot_guid(const unsigned char *guid16);  /* baked boot-disk id */
EFI_STATUS topology_init(void);

/* Parse the baked boot-disk GUID (os_adapter_boot_guid=, 32 raw hex chars = the GPT
 * disk-GUID on-disk bytes; dashes tolerated) into 16 bytes.  Returns 1 on OK. */
static int parse_boot_guid_hex(const char *s, unsigned char out[16])
{
    int n = 0;
    while (*s && n < 32) {
        char c = *s++;
        int v;
        if      (c >= '0' && c <= '9') v = c - '0';
        else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
        else continue;                       /* skip dashes / separators */
        if ((n & 1) == 0) out[n >> 1] = (unsigned char)(v << 4);
        else              out[n >> 1] |= (unsigned char)v;
        n++;
    }
    return n == 32;
}
void       disk_detect_all(void);
void       disk_optical_start(void);
void       disk_attach_to_controllers(void);

/* Split into two phases for the Y boot flow (DESIGN §2.1): the HOST phase
 * (register the block devices) must run BEFORE
 * the POST screen so the entry can read display settings + the logo off the meta
 * partition and draw the screen already correctly scaled.  The GUEST phase
 * (topology + emu_disks + wire to the guest IDE controller) needs the ATA
 * controller from guest_machine_init, so it runs later — it is the "Scanning Host
 * Disks" checklist step.  topology_init now sees the mounted meta (real
 * /TOPOLOGY.INI) since meta_mount runs between the two phases. */
void vmm_attach_storage_host(void)
{
    /* Push the baked boot-disk identity (os_adapter_boot_guid= on the kernel cmdline,
     * forwarded by appliance-init) BEFORE any disk is scanned, so the GPT disk-GUID
     * match — not /dev enumeration order — decides which disk is host/primary. */
    const char *bg = getenv("OS_ADAPTER_BOOT_GUID");
    if (bg && *bg) {
        unsigned char guid[16];
        if (parse_boot_guid_hex(bg, guid)) {
            host_disk_set_boot_guid(guid);
            printf("  [..] boot-disk identity: os_adapter_boot_guid=%s\n", bg);
        } else {
            printf("  [WARN] bad os_adapter_boot_guid='%s' — falling back to the META-carrying disk\n", bg);
        }
    }

    /* OS_ADAPTER_DISK = our boot disk (the appliance / USB layout: ESP + META).
     * Optional: when META is a machine FOLDER (dev-box, install-folder boot —
     * docs/platform/DESIGN-INSTALL-LAYOUT.md) there is no boot disk to register,
     * and the guest's disks still attach (image files · KVM_HOST_DISKS). */
    const char *path = getenv("OS_ADAPTER_DISK");
    if (path && *path) {
        host_disk_t *bd = host_disk_register_blockdev(path);   /* registers + reads disk identity */
        if (!bd)
            printf("  [FAIL] could not register block device %s\n", path);
        else
            host_disk_enum_model(bd, path);
        if (bd && getenv("OSA_INSTALL_VOLUME")) {
            /* Install-folder boot: the disk holding the host volume (NTFS · ext4 …) has
             * no META partition to recognise it by and may have no GPT GUID — it is ours
             * because appliance-init found the install folder on it.  Never the guest's. */
            bd->is_host_disk = TRUE;
            printf("  [..] host disk %s holds the install volume %s — hidden from the guest\n",
                   path, getenv("OSA_INSTALL_VOLUME"));
        }
    }

    /* §5.1 host_disk TRANSFORM: enumerate the kernel's OTHER block devices so
     * the identity scan sees ALL disks: the host/boot disk is whichever disk
     * matches the baked boot GUID (or, with none, carries our META), which may
     * be a disk that appliance-init did not pick as OS_ADAPTER_DISK — and it
     * must be known before topology binds passthrough slots, or it could be
     * handed to the guest.  Dev-box restricts to KVM_HOST_DISKS for safety;
     * the appliance walks /sys/block. */
    host_disk_enumerate_kernel();
    g_disk_attached = 1;           /* host disk registered */
    printf("  [..] host disks registered (boot-disk hint: %s)\n", (path && *path) ? path : "none — META is a folder");

    /* Enumerate fs_volume partitions (incl. our META) so
     * volume-refs resolve — mount_topology_images (disk_attach_to_controllers,
     * below) opens fdd/cd media via fs_volume_open_by_ref("meta:/…").  Bare metal
     * does this in host.c after the host-disk scan; on the pivot it had only run
     * inside the picker selftest, so a configured floppy image was "unresolved". */
    fs_volume_init();
    fflush(stdout);
}

void vmm_attach_storage_guest(void)
{
    if (!g_disk_attached) { usb_ports_start(); return; }   /* no disk registered in the host phase */
    topology_init();               /* reads /TOPOLOGY.INI from meta, else defaults */
    disk_detect_all();             /* emu_disks from topology + bind image/passthrough disks */
    disk_attach_to_controllers();  /* wire primary HDD -> IDE ch0 master */
    usb_ports_start();             /* §usb-live — what is on the guest's USB ports, then followed */
    host_disk_hotplug_start();
    disk_optical_start();          /* the machine's own CD/DVD drive, if one was bound */
    printf("  [..] guest storage attached\n");
    fflush(stdout);
}

/* async-signal-safe "label<uint>\n" to stdout (no stdio in the SIGALRM path).
 * Writes the label directly (any length), then the decimal + newline. */
static void write_uint(const char *label, UINT32 v)
{
    size_t len = 0;
    while (label[len]) len++;
    (void)!write(1, label, len);
    char d[12]; int di = 0;
    if (v == 0) d[di++] = '0';
    while (v) { d[di++] = (char)('0' + v % 10); v /= 10; }
    char out[13]; int n = 0;
    while (di) out[n++] = d[--di];
    out[n++] = '\n';
    (void)!write(1, out, (size_t)n);
}

/* Watchdog: a no-disk run exits early from dbg_putc on "No bootable device";
 * a run that reached a boot sector goes quiet after the jump (the guest OS writes
 * to VGA, not the debug port), so the watchdog is the normal terminator there. */
static void watchdog(int sig)
{
    log_ring_drain_sync();                                 /* §log-ring — 판정 줄보다 앞선 로그를 먼저 */
    (void)sig;
    static const char ok[]  = "\n[watchdog] SeaBIOS reached a boot sector (see the \"Booting from ...\" line for the device); guest code running on VGA (not the debug port)\nRESULT: PASS — SeaBIOS boots a guest via KVM.\n";
    static const char nob[] = "\n[watchdog] boot devices attached but SeaBIOS could not boot any of them — see trace\nRESULT: FAIL\n";
    static const char pci[] = "\n[watchdog] POST reached PCI init but stalled before boot-device search — see trace\nRESULT: INCOMPLETE\n";
    static const char ban[] = "\n[watchdog] SeaBIOS banner seen but POST stalled before PCI init — see trace\nRESULT: INCOMPLETE\n";
    static const char bad[] = "\n[watchdog] no SeaBIOS banner within window — see trace\nRESULT: FAIL\n";
    if (g_saw_bootjump) {
        extern UINT64 guest_surface_nonzero(void);
        write_uint("[watchdog] timer-wheel probe fires (wheel serviced between vmexits) = ",
                   (UINT32)g_probe_ticks);
        write_uint("[watchdog] guest_surface non-zero pixels (VGA rendered the screen) = ",
                   (UINT32)guest_surface_nonzero());
        (void)!write(1, ok, sizeof ok - 1); _exit(0);
    }
    if (g_disk_attached && g_saw_boot) { (void)!write(1, nob, sizeof nob - 1); _exit(2); }
    if (g_saw_pci_init) { (void)!write(1, pci, sizeof pci - 1); _exit(2); }
    if (g_saw_seabios)  { (void)!write(1, ban, sizeof ban - 1); _exit(2); }
    (void)!write(1, bad, sizeof bad - 1); _exit(3);
}

/* Final verdict — runs whether the VM stops on its own (vcpu_session returns)
 * or the watchdog fires.  A full POST exits early from dbg_putc ("No bootable
 * device"); reaching here means it stopped/stalled before that. */
static void verdict(void)
{
    if (g_saw_bootjump)
        printf("\nRESULT: PASS — SeaBIOS boots a guest via KVM "
               "(boot device = the preceding \"Booting from ...\" line).\n");
    else if (g_disk_attached && g_saw_boot)
        printf("\n[FAIL] boot devices attached but SeaBIOS could not boot any of them\n"
               "RESULT: FAIL\n");
    else if (g_saw_boot)   /* no-disk run — dbg_putc normally _exit()s on it */
        printf("\nRESULT: PASS — SeaBIOS POST runs to completion on src/vmm_main.c via KVM.\n");
    else if (g_saw_pci_init)
        printf("\n[INCOMPLETE] POST reached PCI init but stopped before boot-device search\n"
               "RESULT: INCOMPLETE\n");
    else if (g_saw_seabios)
        printf("\n[INCOMPLETE] SeaBIOS banner seen but POST stopped before PCI init\n"
               "RESULT: INCOMPLETE\n");
    else
        printf("\n[FAIL] no SeaBIOS banner reached the debugcon\nRESULT: FAIL\n");
}

/* §selftest — 호스트 기능 셀프테스트 선택기.  SELFTEST=<이름>[:<초>][,<이름>[:<초>]...][,dump=<접두어>]
 *
 *   예) SELFTEST=exec:8     SELFTEST=snap,net:8     SELFTEST=setup:8,memview:14,dump=/tmp/ui-
 *
 * dump=<접두어> 는 테스트가 아니라 옵션이다: 화면을 그리는 테스트(ui·setup·memview·
 * exec·hostlog·snapui)가 판정 순간의 hypervisor_surface 를 <접두어><이름>.ppm 으로
 * 남긴다 — 테스트마다 파일이 달라 한 판에 여럿을 켜도 안 덮는다.  토큰은 `,`·공백으로
 * 나뉘므로 접두어에 둘 다 못 쓴다.
 *
 * 타이머 종류는 <초> 뒤에 한 번 발화한다(생략 시 SELFTEST_DEFAULT_SECS).  부팅 전
 * 종류(snap·ports-snap·fs)는 게스트가 돌기 전에 한 번 돌고 <초> 를 무시한다 —
 * fs 는 fs/volume.c 의 볼륨 열거가 vmm_selftest_wanted("fs") 로 묻는다.  결과는
 * 각 테스트가 `[<태그>] PASS/FAIL` 로 찍는다 — tools/pivot-run.sh 가 그걸 판정한다.
 * ★Setup 을 키 주입으로 모는 것(setup·memview·exec·hostlog·snapui)은 게스트 시작 전
 * Setup 에서 출발한다 — 표의 in_setup 이 그걸 vmm_main 에 알려 FORCE_SETUP 없이도
 * Setup 에 들어간다.  이것들끼리 같은 초에 겹치면 키가 섞인다 — 초를 벌려라.
 * 모르는 이름은 멈춘다: 오타로 테스트가 «조용히 안 도는» 판이 PASS 처럼 읽힌다. */
#define SELFTEST_DEFAULT_SECS 8

static const struct {
    const char *name;
    void      (*tick)(void *, UINT64);   /* NULL = 부팅 전 종류(인라인) */
    BOOLEAN     in_setup;                /* 게스트 시작 전 Setup 에서 출발 */
} k_selftests[] = {
    { "input",         selftest_tick },
    { "ui",            ui_selftest_tick },
    { "setup",         setup_selftest_tick,   TRUE },
    { "memview",       memview_selftest_tick, TRUE },
    { "exec",          exec_selftest_tick,    TRUE },
    { "hostlog",       hostlog_selftest_tick, TRUE },
    { "picker",        picker_selftest_tick },
    { "snapui",        snapui_selftest_tick,  TRUE },   /* 두 단 메뉴 탐색이 불안정 — 수동용 */
    { "gallery",       shot_gallery_tick },
    { "shot",          shot_selfcheck_tick },
    { "net",           net_selfcheck_tick },
    { "reset",         reset_test_tick },
    { "pwrbtn",        pwrbtn_test_tick },
    { "snap-paused",   snap_paused_test_tick },
    { "snap-save0",    snap_save_slot0_tick },       /* 두 판짜리: 1판 */
    { "snap-autoload", snap_autoload_check_tick },   /* 2판 — tools/snap-autoload-test.sh */
    { "snap",          NULL },
    { "ports-snap",    NULL },
    { "fs",            NULL },   /* fs/volume.c — 모든 FAT/ext/NTFS 볼륨 마운트·루트·첫 파일 */
};
#define N_SELFTESTS ((int)(sizeof k_selftests / sizeof k_selftests[0]))

static int g_selftest_secs[N_SELFTESTS];   /* 0 = 안 걸림, >0 = 발화 초 */
static char g_selftest_dump[200];          /* dump=<접두어>, 빈 문자열 = 안 남김 */

static void selftest_parse(void)
{
    static BOOLEAN done;
    if (done) return;
    done = TRUE;
    const char *e = getenv("SELFTEST");
    if (!e || !*e) return;
    char buf[256];
    snprintf(buf, sizeof buf, "%s", e);
    for (char *tok = strtok(buf, ", "); tok; tok = strtok(NULL, ", ")) {
        if (!strncmp(tok, "dump=", 5)) {           /* 옵션 — ':' 로 초를 떼기 «전» */
            snprintf(g_selftest_dump, sizeof g_selftest_dump, "%s", tok + 5);
            printf("[selftest] dump → %s<이름>.ppm\n", g_selftest_dump);
            continue;
        }
        char *colon = strchr(tok, ':');
        int secs = colon ? atoi(colon + 1) : 0;
        if (colon) *colon = 0;
        int i;
        for (i = 0; i < N_SELFTESTS; i++)
            if (!strcmp(tok, k_selftests[i].name)) break;
        if (i == N_SELFTESTS) {
            fprintf(stderr, "SELFTEST: 모르는 이름 '%s' — 등록된 것:", tok);
            for (int j = 0; j < N_SELFTESTS; j++) fprintf(stderr, " %s", k_selftests[j].name);
            fprintf(stderr, "\n");
            exit(1);
        }
        g_selftest_secs[i] = secs > 0 ? secs : SELFTEST_DEFAULT_SECS;
        printf("[selftest] %s armed (%s)\n", k_selftests[i].name,
               k_selftests[i].tick ? "timer" : "pre-boot");
    }
}

static void selftest_dump(const char *name)
{
    selftest_parse();
    if (!g_selftest_dump[0]) return;
    char path[256];
    snprintf(path, sizeof path, "%s%s.ppm", g_selftest_dump, name);
    FILE *f = fopen(path, "wb");
    if (!f) { printf("[selftest] dump %s: open failed\n", path); return; }
    surface_t *s = &hypervisor_surface;
    fprintf(f, "P6\n%u %u\n255\n", s->w, s->h);
    for (UINT32 y = 0; y < s->h; y++)
        for (UINT32 x = 0; x < s->w; x++) {
            UINT32 c = s->pixels[(size_t)y * s->stride + x];
            unsigned char rgb[3] = { (c >> 16) & 0xff, (c >> 8) & 0xff, c & 0xff };
            fwrite(rgb, 1, 3, f);
        }
    fclose(f);
    printf("[%s-selftest] hypervisor_surface dumped to %s (%ux%u)\n", name, path, s->w, s->h);
}

BOOLEAN vmm_selftest_needs_setup(void)
{
    selftest_parse();
    for (int i = 0; i < N_SELFTESTS; i++)
        if (k_selftests[i].in_setup && g_selftest_secs[i] > 0) return TRUE;
    return FALSE;
}

static BOOLEAN selftest_wanted(const char *name)
{
    selftest_parse();
    for (int i = 0; i < N_SELFTESTS; i++)
        if (!strcmp(name, k_selftests[i].name)) return g_selftest_secs[i] > 0;
    return FALSE;
}

BOOLEAN vmm_selftest_wanted(const char *name) { return selftest_wanted(name); }

void vmm_register_host_sources(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);   /* unbuffered: the watchdog _exit()s
                                         * without flushing, so don't buffer. */
    log_ring_start();                   /* §log-ring — serial 의 COM1 싱크는 링 + 밖 스레드 */
    atexit(verdict);
    selftest_parse();

    /* SELFTEST=snap: snapshot engine memory + GPR round-trip on the vCPU
     * thread (runs on the main thread before vcpu_session — KVM vcpu ioctls in
     * save/load_hw_state must come from the vCPU thread).  Set a marker in guest
     * RAM + a known GPR, save_mem, corrupt both, load_mem, and confirm they're
     * restored: proves the page-RLE + EPT + the vm_op CPU/HW state (incl. the
     * KVM GPR channel — the phase-2 concern) round-trip.  (snapshot_self_check's
     * strict save→load→save byte-compare is the WRONG test here: i8042's load
     * intentionally injects modifier-release breaks, so it's non-idempotent by
     * design.)  Restores the pre-test state so the guest boots clean. */
    if (selftest_wanted("snap") && guest_pages && guest_pages[0]) {
        const UINT8  MARK = 0xAB;
        const UINT64 GPR  = 0xDEADBEEFCAFEBABEULL;
        UINT8  mem0  = guest_pages[0][0];
        UINT64 rbx0  = vcpu_gpr(vcpu, VM_GPR_RBX);

        guest_pages[0][0] = MARK;
        vcpu_set_gpr(vcpu, VM_GPR_RBX, GPR);

        UINT64 cap = 64ULL << 20, sz = 0;
        UINT8 *buf = malloc(cap);
        EFI_STATUS ss = buf ? snapshot_save_mem(buf, cap, &sz) : EFI_OUT_OF_RESOURCES;

        guest_pages[0][0] = 0xFF;                       /* corrupt both */
        vcpu_set_gpr(vcpu, VM_GPR_RBX, 0);

        EFI_STATUS sl = (ss == EFI_SUCCESS) ? snapshot_load_mem(buf, sz) : EFI_ABORTED;
        UINT8  mem_back = guest_pages[0][0];
        UINT64 rbx_back = vcpu_gpr(vcpu, VM_GPR_RBX);
        int mem_ok = (mem_back == MARK), gpr_ok = (rbx_back == GPR);

        printf("[snap-selfcheck] save=0x%llx (%lluB) load=0x%llx | guest mem[0] %02x->ff->%02x (%s) | "
               "RBX %016llx->0->%016llx (%s)\n",
               (unsigned long long)ss, (unsigned long long)sz, (unsigned long long)sl,
               mem0, mem_back, mem_ok ? "RESTORED" : "BAD",
               (unsigned long long)GPR, (unsigned long long)rbx_back, gpr_ok ? "RESTORED" : "BAD");
        if (ss == EFI_SUCCESS && sl == EFI_SUCCESS && mem_ok && gpr_ok)
            printf("[snap-selfcheck] PASS — snapshot engine memory + GPR round-trip on KVM\n");
        else
            printf("[snap-selfcheck] FAIL — save=%d load=%d mem=%d gpr=%d\n",
                   ss == EFI_SUCCESS, sl == EFI_SUCCESS, mem_ok, gpr_ok);

        guest_pages[0][0] = mem0;                       /* restore pre-test state */
        vcpu_set_gpr(vcpu, VM_GPR_RBX, rbx0);
        free(buf);
        fflush(stdout);
    }

    /* SELFTEST=ports-snap: COM/LPT/super-I/O snapshot round-trip.
     *
     * ★A restore check needs MOVING state (feedback_a_restore_check_needs_moving_state),
     * and for these three devices the state that moves furthest is the DECODE:
     * the super I/O relocates a UART and opens the ECP window, and both of those
     * change which addresses answer at all.  So the probe drives the chip the way
     * a period BIOS does — through the port handlers, i.e. exactly the bytes a
     * guest OUT would deliver — moves COM1 to 0x3E8 and turns ECP on, saves,
     * puts the machine BACK to its power-on map, and then loads.
     *
     * The teeth are the negative halves: after the restore 0x3F8 must be DEAD
     * (the port moved) and 0x778 must be ALIVE (ECP is on).  A module that
     * restored register contents but not the mapping passes every positive
     * check and fails those two.  It runs before the guest does, so the whole
     * sequence is ours; the pre-test machine is put back at the end by loading
     * a snapshot taken before any of it. */
    if (selftest_wanted("ports-snap")) {
        #define PIO_W(port, v)  do { ioport_write8_fn _f = ioport_get_write8((UINT16)(port)); \
                                     if (_f) _f((UINT16)(port), (UINT8)(v)); } while (0)
        #define PIO_R(port)     ({ ioport_read8_fn _f = ioport_get_read8((UINT16)(port));     \
                                   _f ? _f((UINT16)(port)) : (UINT8)0xFF; })
        #define DECODES(port)   (ioport_get_read8((UINT16)(port)) != NULL)

        if (!DECODES(0x3F8) || !DECODES(0x3F0)) {
            printf("[ports-snap] SKIP — needs a chassis with COM1 and a super I/O "
                   "(com1=%d sio=%d)\n", DECODES(0x3F8), DECODES(0x3F0));
        } else {
            UINT64 cap = 64ULL << 20, sz0 = 0, sz = 0;
            UINT8 *pre = malloc(cap), *buf = malloc(cap);
            EFI_STATUS s0 = (pre && buf) ? snapshot_save_mem(pre, cap, &sz0)
                                         : EFI_OUT_OF_RESOURCES;

            /* --- build a state no power-on machine is in --- */
            PIO_W(0x3F0, 0x87); PIO_W(0x3F0, 0x87);         /* unlock (key x2) */
            PIO_W(0x3F0, 0x24); PIO_W(0x3F1, 0xFA);         /* COM1 -> 0x3E8 */
            PIO_W(0x3F0, 0x09); UINT8 cr09 = PIO_R(0x3F1);
            PIO_W(0x3F1, (UINT8)(cr09 | 0x80));             /* extended modes on */
            PIO_W(0x3F0, 0x00); UINT8 cr00 = PIO_R(0x3F1);
            PIO_W(0x3F1, (UINT8)(cr00 | 0x08));             /* LPT -> ECP */
            PIO_W(0x3EF, 0x5A);                             /* COM1 scratch @ new base */
            PIO_W(0x2F9, 0x0A);                             /* COM2 IER */
            PIO_W(0x378, 0xC3);                             /* LPT data latch */
            PIO_W(0x77A, 0x34);                             /* ECR mode 001 */

            int armed = (PIO_R(0x3EF) == 0x5A) && (PIO_R(0x77A) == 0x35) &&
                        !DECODES(0x3F8);
            EFI_STATUS ss = (s0 == EFI_SUCCESS) ? snapshot_save_mem(buf, cap, &sz)
                                                : EFI_ABORTED;

            /* --- put the machine back the way it powers up --- */
            PIO_W(0x3F0, 0x24); PIO_W(0x3F1, 0xFE);         /* COM1 home to 0x3F8 */
            PIO_W(0x3F0, 0x00); PIO_W(0x3F1, cr00);         /* ECP off again */
            PIO_W(0x3F0, 0x09); PIO_W(0x3F1, cr09);
            PIO_W(0x3FF, 0x00); PIO_W(0x2F9, 0x00); PIO_W(0x378, 0x00);
            PIO_W(0x3F0, 0xAA);                             /* re-lock the window */
            int wiped = DECODES(0x3F8) && !DECODES(0x77A) && (PIO_R(0x3FF) == 0x00);

            EFI_STATUS sl = (ss == EFI_SUCCESS) ? snapshot_load_mem(buf, sz)
                                                : EFI_ABORTED;

            /* --- what the restore has to bring back --- */
            int moved   = !DECODES(0x3F8) && DECODES(0x3E8);   /* the relocation */
            int scratch = (PIO_R(0x3EF) == 0x5A);
            int ecpwin  = DECODES(0x77A) && (PIO_R(0x77A) == 0x35);
            int latch   = (PIO_R(0x378) == 0xC3);
            int ier2    = (PIO_R(0x2F9) == 0x0A);
            PIO_W(0x3F0, 0x24);                               /* still unlocked? */
            int chipreg = (PIO_R(0x3F1) == 0xFA);

            printf("[ports-snap] armed=%d wiped=%d save=0x%llx (%lluB) load=0x%llx | "
                   "moved=%d scratch=%d ecpwin=%d latch=%d ier2=%d chipreg=%d\n",
                   armed, wiped, (unsigned long long)ss, (unsigned long long)sz,
                   (unsigned long long)sl, moved, scratch, ecpwin, latch, ier2, chipreg);
            if (armed && wiped && ss == EFI_SUCCESS && sl == EFI_SUCCESS &&
                moved && scratch && ecpwin && latch && ier2 && chipreg)
                printf("[ports-snap] PASS — COM/LPT/super-I/O state and decode round-trip\n");
            else
                printf("[ports-snap] FAIL\n");

            if (s0 == EFI_SUCCESS)
                snapshot_load_mem(pre, sz0);                /* pre-test machine back */
            free(pre); free(buf);
            fflush(stdout);
        }
        #undef PIO_W
        #undef PIO_R
        #undef DECODES
    }

    signal(SIGALRM, watchdog);
    /* Run-length watchdog.  KVM_RUN_SECS:
     *   0       = unbounded — no watchdog, run until the user quits.  The
     *             interactive make targets (new / new-qemu / new-drm) set this.
     *   N > 0   = exit after N s (pivot-run.sh, run-appliance-qemu.sh tests).
     *   unset   = 10 s bring-up safety bound, so a bare ./kvm-vmm or a script
     *             that forgot the env can't hang. */
    const char *secs = getenv("KVM_RUN_SECS");
    int run_n = secs ? atoi(secs) : -1;
    if (run_n != 0)
        alarm(run_n > 0 ? (unsigned)run_n : 10);
    /* No PIT timerfd here anymore — the real pit.c registers IRQ0 on the
     * timerfd-driven timer wheel (timer_init in vmm_main), and host_kvm_wait's
     * poll set carries that wheel's timerfd.  Register a HOST-clock probe to
     * confirm the wheel is serviced during active guest execution. */
    timer_register_host(probe_tick, NULL, 10000);   /* 10 ms wheel probe */

    /* §anomaly-dump (guest/debug/blkring.h) — 게스트 정지 감시.  vcpu.c 의
     * no-forward-progress 가드는 실행 루프 «안에서» 도는 것이라, vCPU 가 장치
     * 뮤텍스에 블록돼 루프에 도달조차 못 하는 모양은 못 잡는다.  그래서 호스트
     * 타이머에서 blkring_count() 만 비교한다 — 게스트 부하 0, 판정 창 4틱(2초). */
    timer_register_host(blkring_wedge_tick, NULL, 500000);

    /* Input: register the host input backend (SDL wake-fd, or evdev devices)
     * in the host poll set — main thread, before vcpu_session's poll(). */
    host_input_register();

    /* i8042 입력 막힘 감시 (위 kbd_wedge_watch_thread) — DBG_CLASSES=KWEDGE 가 켜진
     * 동안만 잰다.  스레드는 늘 떠 있고 250 ms 마다 클래스만 본다: 실행 중 토글
     * (콘솔 `log KWEDGE on`)이 되게.  DEBUG_MODE=0 이면 띄우지 않는다. */
#if DEBUG_MODE >= 1
    {
        pthread_t fw;
        pthread_create(&fw, NULL, kbd_wedge_watch_thread, NULL);
        pthread_detach(fw);
    }
#endif

    /* TEST_ENGINE=… — parse now (fail fast); applied at the COM's first BREAK. */
    testcpu_parse();


    /* SHOT_PATH: on-demand composite-surface dump via SIGUSR1 (prun `shot`). */
    g_shot_path = getenv("SHOT_PATH");
    if (g_shot_path && *g_shot_path) {
        signal(SIGUSR1, shot_sig);
        timer_register_host(shot_dump_tick, NULL, 100000ULL);   /* 100ms poll */
#ifdef _WIN32
        osa_win_signal_event(SIGUSR1, "osa-shot", shot_sig);    /* no signals: a named event per pid (compat.c) */
#endif
    }

    /* MODESET_DUMP: capture the frames around every geometry change. */
    g_mdump_prefix = getenv("MODESET_DUMP");
    if (g_mdump_prefix && *g_mdump_prefix)
        timer_register_host(modeset_dump_tick, NULL, 2000ULL);   /* 2ms poll */

    /* KEY_PATH: headless key injection via SIGUSR2 (prun open/cmd/cont). */
    g_key_path = getenv("KEY_PATH");
    if (g_key_path && *g_key_path) {
        signal(SIGUSR2, key_sig);
        timer_register_host(key_pump_tick, NULL, 100000ULL);    /* 100ms poll */
#ifdef _WIN32
        osa_win_signal_event(SIGUSR2, "osa-key", key_sig);
#endif
    }

    /* §exec-safe, 받는 쪽 절반 (host/reset.c 의 짝).  re-exec 로 들어온 프로세스는
     * 이 셋을 **블록된 채로** 물려받는다 — execve 가 disposition 만 되돌리고 마스크는
     * 보존하기 때문에, 보내는 쪽이 그렇게 막아 두지 않으면 핸들러를 걸기 전 창에서
     * 죽는다.  핸들러를 건 **뒤인** 여기서 푼다.  첫 부팅에서는 원래 안 막혀 있으므로
     * no-op 다.  ★푸는 걸 빼먹으면 재부팅 뒤 헤드리스 `shot`/`cmd` 가 신호를 pending
     * 에 쌓아 두고 조용히 안 듣는다(그때는 «리셋이 입력을 깨뜨렸다» 로 보인다). */
    {
        sigset_t s;
        sigemptyset(&s);
        sigaddset(&s, SIGUSR1);
        sigaddset(&s, SIGUSR2);
        sigaddset(&s, SIGALRM);
        pthread_sigmask(SIG_UNBLOCK, &s, NULL);
    }

    /* §selftest — 타이머 종류 셀프테스트 (SELFTEST=…, 선택기는 위 표). */
    for (int i = 0; i < N_SELFTESTS; i++)
        if (k_selftests[i].tick && g_selftest_secs[i] > 0)
            timer_register_host(k_selftests[i].tick, NULL,
                                (UINT64)g_selftest_secs[i] * 1000000ULL);
}
