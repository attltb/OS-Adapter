/*
 * vmm_main.c — Linux/KVM VMM entry point (DESIGN-LINUX-KVM-PIVOT §5.3).
 *
 * Replaces efi_main (src/main.c) for the Linux target: a plain userspace
 * process, no UEFI / ExitBootServices / GOP and no host_init bare-metal bring-up
 * (APIC/IOAPIC/AP-startup/clock-calibration/host-ISR wrappers — all §5.1 REMOVE).
 * It stands the KVM VM up, initializes the guest-side device models we keep, and
 * hands control to the shared, platform-neutral guest session (vcpu_session →
 * vcpu_run, the same loop the bare-metal build runs).
 *
 * Two seams stay behind weak hooks so this entry is pure boot orchestration:
 *   vmm_load_guest()           — place guest firmware/boot image, return entry IP.
 *                                Product: SeaBIOS at the reset vector.  Dev-box:
 *                                a demo guest (src/host/vmm_test.c).
 *   vmm_register_host_sources() — register §5.4 host event fds (PIT timerfd,
 *                                evdev, …) with the host-event backend.
 *
 * Linux-hosted: excluded from the freestanding EFI build (like kvm.c /
 * host/kvm_wait.c).  Built today by the dev-box (make -C the VMM build (vmm.mk)
 * run-vmm); becomes the product entry when the full device set + SeaBIOS load
 * land in later increments.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* REG_RIP/REG_RSP in <ucontext.h> for the crash handler */
#endif
#include "tools/hist.h"
#include "host/usbdev.h"
#include "config/host_clock.h"
#include "host/hugepage.h"
#include "vm.h"
#include "tools/debug/debug_printf.h"
#include "tools/serial.h"        /* serial_log_repeat_suppress — LOG_REPEATS */
#include "vmm.h"
#include "kvm.h"
#include "host/event.h"
#include "host/mem.h"
#include "tools/tsc.h"
#include "tools/timer.h"
#include "tools/snapshot.h"      /* boot auto-load: experiment initial_state */
#include "tools/metadata.h"      /* META_PATH_SNAPSHOT — name the file in the fatal */
#include "guest/cpu/x86/vm/vcpu.h"
#include "guest/machine.h"
#include "guest/cpuid/cpuid.h"   /* cpuid_program_kvm — feed KVM the fixed CPUID */
#include "guest/cpu/x86/cpu_clock.h"   /* cpu_clock_select */
#include "guest/cpu/x86/timing/cpu_timing.h"   /* cpu_timing_select */
#include "guest/fw_cfg/fw_cfg.h"  /* fw_cfg_reload — rebuild bootorder after disks attach */
#include "guest/cmos/cmos.h"    /* cmos_set_boot_sequence — period-BIOS boot order */
#include "config/boot_cfg.h"    /* boot_cfg_get — the priority list both consumers read */
#include "guest/command.h"
#include "render/render_ctx.h"   /* render_ctx_init — guest_surface for the VGA model */
#include "render/present.h"      /* present_init — host-clock present tick (§2.4) */
#include "host/ro_volume.h"
#include "ui/ui.h"               /* hypervisor UI state machine (UI-campaign incr 1) */
#include "ui/ui_manager.h"       /* §manager — OS Adapter Manager (no machine) */
#include "ui/manager_create.h"   /* mgr_machine_id — MACHINE.INI [machine] id */
#include "host/runreg.h"
#include "host/seat.h"
#include "guest/disk/disk.h"     /* disk_lock_refused — §pool-lock */
#include "guest/disk/disk_pool.h" /* disk_pool_set_identity — §pool-gen */
#include "render/fb.h"           /* fb.width/height — the Manager draws at the output size */
#include <sys/stat.h>            /* mkdir — the Manager's own folder */
#include "guest/debug/trap.h"    /* 통합 트랩 — TRAP=resume/... (docs/debug/DESIGN-TRAP.md) */
#include "ui/ui_toast.h"         /* read-only host volume notice */
#include "ui/ui_boot.h"          /* vintage-POST checklist over the CPU render path */
#include "ui/ui_setup.h"         /* pre-VM Setup (Del→Setup, UI-campaign incr 2) */
#include "driver/input_router.h" /* host input dispatch + hotkeys (UI-campaign incr 1) */
#include "driver/early_del.h"    /* DEL latch → pre-VM Setup entry (UI-campaign incr 2) */
#include <sys/ioctl.h>        /* TIOCGWINSZ — §mgr-diag */
#include <sys/wait.h>          /* §mgr-no-gpu */
#include <fcntl.h>
#include <errno.h>
#include "fs/meta.h"             /* meta_mount — read /SETUP.INI + logo off meta FAT */
#include "config/setup_cfg.h"        /* setup_cfg_init — display settings -> postfx */
#include "tools/tsc.h"               /* host_boot_stamp — boot timeline */
#include "tools/host_disk.h"      /* host_disk_get — the boot disk for the META fallback */
#include "guest/pm/s3.h"            /* §s3-carry */
#include "ui/sysconfig.h"           /* CPU-line resolver + System Configurations table */

/* Display backend seam (host_drm / host_sdl_fb): allow promotion from the
 * firmware framebuffer to the GPU's DRM at the POST→guest handoff (§2.1). */
void host_display_promote(void);
int  host_display_in_splash(void);
int  host_display_settled(void);
int  host_display_promoted(void);
int  host_display_accel_enabled(void);   /* is there a graphics-acceleration step at all? */
#include "guest/vga/vga_state.h" /* vs.memory — confirm the table reached guest VRAM */
#include "driver/kbd_dev.h"      /* host keyboard abstraction (§5.1 TRANSFORM) */
#include "driver/mouse_dev.h"    /* host mouse abstraction (§5.1 TRANSFORM) */
#include "host/net.h"  /* host network backend (§5.4 SLIRP) */

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>
#include <execinfo.h>
#include <signal.h>
#include <ucontext.h>
#include "render/surface.h"      /* surface_t fields for the POST pixel-audit dump */
#include <time.h>
#include <sys/mman.h>

/* Guest RAM size — resolved at entry from /SETUP.INI [system] ram_mb (read off
 * the meta partition before the RAM is allocated); this default applies only when
 * there's no config (no disk / no meta).  Clamped to a sane range.  The resolved
 * size flows to mmap + KVM_SET_USER_MEMORY_REGION + host_kvm_mem_init, which sets
 * g_guest_ram_mb — and cmos_init derives SeaBIOS's RamSize (CMOS 0x30/0x34) from
 * that, so the whole chain stays consistent. */
#define GUEST_RAM_DEFAULT_MB  16u
#define GUEST_RAM_MIN_MB       4u
#define GUEST_RAM_MAX_MB    1024u

/* The global vCPU singleton (svm.c owns it on bare metal; svm.c is §5.1 REMOVE,
 * so the Linux entry owns it here). */
vcpu_t *vcpu;

/* Weak boot seams — see vmm.h.  Defaults: reset-vector entry, no firmware. */
__attribute__((weak)) vmm_entry_t vmm_guest_entry(void)
{
    return (vmm_entry_t){ .cs_sel = 0xF000, .cs_base = 0xF0000, .ip = 0xFFF0 };
}
__attribute__((weak)) void vmm_load_guest(void *ram, UINTN size) { (void)ram; (void)size; }
__attribute__((weak)) void vmm_register_host_sources(void) {}
void host_power_off(void);
__attribute__((weak)) BOOLEAN vmm_selftest_needs_setup(void) { return FALSE; }
__attribute__((weak)) BOOLEAN vmm_selftest_wanted(const char *name) { (void)name; return FALSE; }
__attribute__((weak)) void vmm_attach_storage(void) {}

static vcpu_t g_vcpu;

/* Calibrate tsc_per_us against CLOCK_MONOTONIC.  Bare metal does this in boot.c
 * (PIT-based), which is §5.1 REMOVE — so the Linux entry must set it, or every
 * TSC-based time source reads zero elapsed (tsc_to_us returns 0 when
 * tsc_per_us==0): the ACPI PM timer never advances and SeaBIOS's delay loops
 * spin forever.  tsc_rdtsc() reads the host TSC, the same clock the device
 * models time against. */
static void host_calibrate_tsc(void)
{
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    UINT64 t0 = tsc_rdtsc();
    UINT64 ns;
    do {
        clock_gettime(CLOCK_MONOTONIC, &b);
        ns = (UINT64)(b.tv_sec - a.tv_sec) * 1000000000ULL
           + (UINT64)(b.tv_nsec - a.tv_nsec);
    } while (ns < 10000000ULL);                  /* ~10 ms window */
    UINT64 ticks = tsc_rdtsc() - t0;
    tsc_per_us = ticks * 1000ULL / ns;           /* host TSC ticks per microsecond */
    if (tsc_per_us == 0) tsc_per_us = 1;
    hist_start();
}

/* Award-style POST upper layout — chipset / CPU / Memory Test rows, between the
 * header and the "Preparing Host Devices..." checklist.  Mirrors the bare-metal
 * boot.c (boot_emit_upper_layout + boot_alloc_guest_memory) so the pivot POST
 * screen reads identically (rows 3-7).  The CPU line uses the same [sysconfig]
 * resolver as the System Configurations table.  The Memory Test counter is
 * cosmetic here (the guest RAM is already mmap'd zero) — animated to the
 * configured size for the vintage feel. */
/* Award-style POST upper layout, split in two so the FIRST frame the display
 * ever scans out is already a complete POST screen.
 *
 * ...static() draws rows 3-7 with the memory counter at zero.  It runs BEFORE the
 * display is acquired, where present is a no-op (present_compose returns on
 * !fb.initialized) — it only fills hypervisor_surface.  drm_bringup's
 * paint-before-modeset then puts that finished screen up as the first pixel.
 * Previously all of this ran after the acquire and behind the first
 * ui_boot_present(), which blocked on the promotion, so the screen sat on the
 * near-empty frame from bring-up: a "Press DEL" footer and nothing else.
 *
 * ...animate() runs the counter afterwards, on a screen that is already there.
 * Returns the memory row so the caller can finish it. */
static UINT32 post_upper_layout_static(void)
{
    ui_boot_log_blank();                             /* row 3 */
    /* row 4 — the chipset line is the i440FX board's.  The real 486 board's Award
     * 4.51G has no chipset line: that row is its own BIOS ID («#401A0-0402-1»,
     * 86Box vli486sv2g, 2026-11-24), which our 486 board does not have — blank. */
    if (machine_get()->chipset == MACHINE_CHIPSET_SIS471) ui_boot_log_blank();
    else if (machine_get()->chipset == MACHINE_CHIPSET_I845_ICH2) ui_boot_log("Intel 845 Chipset (Virtual)");   /* 2002 board */
    else ui_boot_log("Intel 440FX PCIset (Virtual)");
    ui_boot_log_blank();                             /* row 5 */

    char cpu_line[80], brand[49], mhz[24];
    UINT32 n = 0;
    UINT32 bl = sysconfig_resolve(SYSCFG_CPU_TYPE, brand, sizeof brand);
    const char *src = bl ? brand : "Unknown";
    for (UINT32 i = 0; src[i] && n < sizeof cpu_line - 1; i++) cpu_line[n++] = src[i];
    const char *mid = " CPU at ";
    for (UINT32 i = 0; mid[i] && n < sizeof cpu_line - 1; i++) cpu_line[n++] = mid[i];
    UINT32 ml = sysconfig_resolve(SYSCFG_CPU_CLOCK_MHZ, mhz, sizeof mhz);
    for (UINT32 i = 0; i < ml && n < sizeof cpu_line - 1; i++) cpu_line[n++] = mhz[i];
    const char *hz = " MHz";
    for (UINT32 i = 0; hz[i] && n < sizeof cpu_line - 1; i++) cpu_line[n++] = hz[i];
    cpu_line[n] = 0;
    ui_boot_log(cpu_line);                           /* row 6 */

    char line[64];
    snprintf(line, sizeof line, "Memory Test : %7uK", 0u);
    ui_boot_log(line);                               /* row 7 */
    return ui_boot_last_row();
}

static void post_memory_animate(UINT32 mrow)
{
    UINT32 total_kb = g_guest_ram_mb * 1024u;   /* the size host_kvm_mem_init set */
    char line[64];
    const UINT32 FRAMES = 12;
    for (UINT32 f = 1; f <= FRAMES; f++) {
        UINT32 kb = (f == FRAMES) ? total_kb : (UINT32)((UINT64)total_kb * f / FRAMES);
        BOOLEAN last = (f == FRAMES);
        snprintf(line, sizeof line, "Memory Test : %7uK%s", kb, last ? " OK" : "");
        ui_boot_log_at(mrow, line);
        ui_boot_present();
        usleep(40000);                               /* ~25 fps vintage tick */
    }
}

/* Fatal-signal backtrace: a VMM crash (SIGSEGV/SIGABRT/SIGBUS/SIGFPE/SIGILL) otherwise dies
 * silently ("Segmentation fault"), giving no clue where in the host code the
 * fault was.  Dump the native backtrace to stderr (captured in the run log),
 * then re-raise with the default handler for the real exit status / core.
 * ★SIGFPE (2026-11-22): Voodoo hvRetrace 의 0 나누기가 로그 한 줄 없이 VMM 을 죽였다 — 이 처리기에 없었다.
 *   JIT 은 x87 #MF 를 받으려고 SIGFPE · SIGILL 에 자기 처리기를 «나중에» 건다 (jit.c jit_fpe_install) — 그것이 처리 못 한
 *   경우는 여기 (vmm_crash_handler) 로 넘긴다. */
void vmm_crash_handler(int sig, siginfo_t *si, void *uc_v);
static void crash_handler(int sig, siginfo_t *si, void *uc_v) { vmm_crash_handler(sig, si, uc_v); }
void vmm_crash_handler(int sig, siginfo_t *si, void *uc_v)
{
    if (getenv("OSA_APPLIANCE")) {
        /* §vmm-died — bare metal has no console: the account goes to a file in the machine's folder.  /init then opens
         * the Manager.  A step below that hangs (a lock the dead thread holds) must not hang the computer: 10 s. */
        const char *mm = getenv("META_MOUNT");
        char p[800];
        signal(SIGALRM, SIG_DFL);
        sigset_t s; sigemptyset(&s); sigaddset(&s, SIGALRM); pthread_sigmask(SIG_UNBLOCK, &s, NULL);
        alarm(10);
        snprintf(p, sizeof p, "%s/CRASH.TXT", mm && *mm ? mm : "/meta");
        int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd >= 0) dup2(fd, 2);
    }
    ucontext_t *uc = (ucontext_t *)uc_v;
    void *rip = (void *)uc->uc_mcontext.gregs[REG_RIP];
    void *rsp = (void *)uc->uc_mcontext.gregs[REG_RSP];
    extern void log_ring_drain_sync(void);
    log_ring_drain_sync();                                       /* §log-ring — 크래시 앞의 로그를 먼저 */
    fprintf(stderr,
        "\n[CRASH] fatal signal %d  fault_addr=%p  rip=%p  rsp=%p\n",
        sig, si->si_addr, rip, rsp);
    fflush(stderr);
    /* ★레지스터와 그 자리의 바이트 — JIT 아레나 안의 크래시는 심볼이 없어 이것이 유일한 단서다. */
    {   const unsigned char *ip = (const unsigned char *)rip; int i;
        fprintf(stderr, "[CRASH] rax=%llx rbx=%llx rcx=%llx rdx=%llx rsi=%llx rdi=%llx rbp=%llx r12=%llx r13=%llx r14=%llx r15=%llx\n",
            (unsigned long long)uc->uc_mcontext.gregs[REG_RAX], (unsigned long long)uc->uc_mcontext.gregs[REG_RBX],
            (unsigned long long)uc->uc_mcontext.gregs[REG_RCX], (unsigned long long)uc->uc_mcontext.gregs[REG_RDX],
            (unsigned long long)uc->uc_mcontext.gregs[REG_RSI], (unsigned long long)uc->uc_mcontext.gregs[REG_RDI],
            (unsigned long long)uc->uc_mcontext.gregs[REG_RBP], (unsigned long long)uc->uc_mcontext.gregs[REG_R12],
            (unsigned long long)uc->uc_mcontext.gregs[REG_R13], (unsigned long long)uc->uc_mcontext.gregs[REG_R14],
            (unsigned long long)uc->uc_mcontext.gregs[REG_R15]);
        if ((uintptr_t)rip < 0x10000) {
            /* a call through a NULL (or tiny) pointer: no bytes to show — reading them faulted inside this handler and
             * lost the evidence (2026-11-26).  The caller is the return address the call left at [rsp]. */
            void *ret = *(void *const *)rsp;
            fprintf(stderr, "[CRASH] rip is a null call — return address [rsp]=%p\n", ret);
            fflush(stderr);
            rip = ret;
        } else {
            fprintf(stderr, "[CRASH] bytes@rip-16:");
            for (i = -16; i < 16; i++) fprintf(stderr, "%s%02x", i == 0 ? " | " : " ", ip[i]);
        }
        fprintf(stderr, "\n"); fflush(stderr); }
    { extern void jit_crash_dump(const void *rip); jit_crash_dump(rip); }   /* JIT 블록 안이면 블록 전체 */
    /* Symbolize the faulting instruction — valid even when the stack is too
     * blown (overflow) to unwind, which is exactly when backtrace() below
     * returns 0 frames. */
    void *one[1] = { rip };
    backtrace_symbols_fd(one, 1, 2);
    void *bt[64];
    int n = backtrace(bt, 64);
    fprintf(stderr, "[CRASH] backtrace (%d frames):\n", n);
    fflush(stderr);
    backtrace_symbols_fd(bt, n, 2);
    log_ring_drain_sync();                                       /* jit_crash_dump 의 serial 줄 */
    if (getenv("OSA_APPLIANCE")) { fsync(2); meta_log_flush(); }  /* §vmm-died — the run's log too */
    { extern void hyb_rec_dump_died(const char *why); hyb_rec_dump_died("crash"); }   /* §hist — after the rest is safe: a fault in here ends us */
    log_ring_drain_sync();
    if (getenv("OSA_APPLIANCE")) meta_log_flush();
    signal(sig, SIG_DFL);
    raise(sig);
}

/* §manager — OS Adapter Manager: the run with no machine (OSA_MANAGER=1; GRUB's
 * first entry, DESIGN-INSTALL-LAYOUT.md stage 4).  No KVM VM, no guest RAM, no
 * device models, no POST — the host display, input and the present pipeline only,
 * then the Manager screen at the monitor's own resolution until the user starts a
 * machine (re-exec as that machine) or powers off.  OSA_INSTALL = the install
 * folder; META_MOUNT = its manager/ folder (the Manager's own settings). */
static int manager_main(void)
{
    const char *inst = getenv("OSA_INSTALL");
    host_boot_stamp("manager: entry");
    render_ctx_init();
    present_init();
    ui_init();                       /* mode BOOT: hypervisor_surface cleared, nothing drawn —
                                      * ui_boot is hidden under OSA_MANAGER (§mgr-no-post) */
    kbd_dev_init();
    mouse_dev_init();
    input_router_init();
    vmm_register_host_sources();     /* input backend · log ring · SHOT_PATH/KEY_PATH (prun) */
    host_boot_stamp("manager: input + log started");

    for (int i = 0; i < 400 && !host_display_settled(); i++) {
        host_poll_events();
        usleep(16000);
    }
    /* Onto the GPU's own device before the size is read: the firmware framebuffer
     * the boot started on may have another mode.  §mgr-no-gpu: not when the boot left
     * the GPU unloaded — the firmware screen IS the Manager's (video=efifb:auto has it at
     * the monitor's native size); the drivers come with the first machine started.
     * (After a machine ran, the drivers are loaded and the Manager is on the GPU again.) */
    const char *dg = getenv("OSA_GPU_DEFERRED");
    if (dg && *dg) {
        serial_printf("[manager] GPU not loaded (§mgr-no-gpu) — on the firmware screen\n");
    } else {
        host_display_promote();
        for (int i = 0; i < 1200 && !host_display_promoted(); i++) {
            host_poll_events();
            usleep(16000);
        }
    }
    UINT32 w = fb.width ? fb.width : 1024, h = fb.height ? fb.height : 768;
    present_pause_worker();
    if (EFI_ERROR(render_ctx_grow_ui(w, h))) { w = HYPERVISOR_SURFACE_W; h = HYPERVISOR_SURFACE_H; }
    host_boot_stamp("manager: display ready");
    ui_manager_init(inst ? inst : "", w, h);
    ui_state_set_manager();
    present_resume_worker();
    host_boot_stamp("manager: screen up");

    /* §mgr-diag (2026-11-24): what the VT in front holds as text (/dev/vcs) — on real
     * hardware a second monitor showed «logs» while the Manager ran on the other one,
     * and this says exactly what they are — then the log ring to the Manager folder
     * (META = manager/ → HOSTLOG.TXT), as a machine does at guest entry (vcpu.c). */
    {
        FILE *vf = fopen("/dev/vcs", "rb");
        if (vf) {
            static char vt[16384];
            size_t vn = fread(vt, 1, sizeof vt - 1, vf);
            fclose(vf);
            vt[vn] = 0;
            UINT32 cols = 0;
            struct winsize ws;
            int tfd = open("/dev/tty0", O_RDONLY | O_CLOEXEC);
            if (tfd >= 0) { if (ioctl(tfd, TIOCGWINSZ, &ws) == 0) cols = ws.ws_col; close(tfd); }
            UINT32 shown = 0;
            for (size_t o = 0; cols && o + cols <= vn && shown < 40; o += cols) {
                size_t e = cols;
                while (e && (vt[o + e - 1] == ' ' || vt[o + e - 1] == 0)) e--;
                if (!e) continue;
                char line[256];
                snprintf(line, sizeof line, "%.*s", (int)(e < 255 ? e : 255), vt + o);
                serial_printf("[mgr-diag] vt: %a\n", line);
                shown++;
            }
            serial_printf("[mgr-diag] vt text: %u non-empty line(s) (cols %u)\n", (UINT64)shown, (UINT64)cols);
        } else serial_printf("[mgr-diag] /dev/vcs: %a\n", strerror(errno));
        FILE *cf = fopen("/proc/consoles", "r");
        if (cf) {
            char l[128];
            while (fgets(l, sizeof l, cf)) { l[strcspn(l, "\n")] = 0; serial_printf("[mgr-diag] console: %a\n", l); }
            fclose(cf);
        }
        meta_log_flush();
    }

    for (;;)
        host_pause_idle();           /* the present worker runs ui_tick → ui_manager */
    return 0;                        /* not reached: Start re-execs, Power Off exits */
}

/* §setup-novm — Setup with no VM (DESIGN-INSTALL-LAYOUT.md §번들 · 원격 매니저):
 * OSA_SETUP_ONLY + OSA_SETUP_NOVM.  The machine's settings (SETUP.INI · TOPOLOGY.INI ·
 * BOOT.INI · CMOS) are files in its folder; Setup edits those, so it needs the host
 * display, input and the config singletons — no KVM, no guest RAM, no device models.
 * Leaving Setup goes back to the Manager (host_power_off §manager-return). */
static int setup_novm_main(void)
{
    host_boot_stamp("setup-novm: entry");
    render_ctx_init();
    present_init();
    ui_init();                       /* ui_boot hidden (OSA_SETUP_ONLY) */
    kbd_dev_init();
    mouse_dev_init();
    input_router_init();
    vmm_register_host_sources();
    vmm_attach_storage_host();       /* host disks — the passthrough candidates */
    topology_init();                 /* /TOPOLOGY.INI */
    boot_cfg_init();                 /* /BOOT.INI */
    cmos_init();                     /* the RTC seed (System Date & Time) … */
    cmos_load_from_disk();           /* … and the machine's saved CMOS (its clock offset) */
    for (int i = 0; i < 400 && !host_display_settled(); i++) {
        host_poll_events();
        usleep(16000);
    }
    host_display_promote();
    for (int i = 0; i < 1200 && !host_display_promoted(); i++) {
        host_poll_events();
        usleep(16000);
    }
    host_boot_stamp("setup-novm: display up");
    ui_setup_set_pre_vm(TRUE);
    ui_setup_enter();
    ui_state_set_setup();
    while (ui_mode_in_setup_family())
        host_pause_idle();
    ui_setup_set_pre_vm(FALSE);
    host_power_off();                /* → the Manager (OSA_FROM_MANAGER) or exit */
    return 0;
}

/* §vmm-died (2026-12-29 user) — the guest cannot go on (KVM gave up, a fatal exit).  This used to end the program, and on
 * bare metal the program's end is the computer's power off: nothing said why, and the next try cost a whole firmware
 * boot.  A machine the Manager started goes back there with the reason; one started from the boot menu ends with
 * DIED_RC, and appliance-init opens the Manager.  Development runs (prun · tests) are as before. */
#define DIED_RC 70
static void machine_died(void)
{
    const char *m = getenv("OSA_MACHINE");
    { extern void hyb_rec_dump_died(const char *why); hyb_rec_dump_died("the machine stopped"); }   /* §hist */
    if (getenv("OSA_FROM_MANAGER")) {
        char n[300];
        snprintf(n, sizeof n, "\"%.60s\" stopped because of an error in OS Adapter.  HOSTLOG.TXT in its folder has the details.",
                 m ? m : "The machine");
        setenv("OSA_NOTICE", n, 1);
        host_power_off();                                        /* → the Manager (§manager-return) */
    }
    if (getenv("OSA_APPLIANCE")) {
        meta_log_flush();
        extern void log_ring_drain_sync(void); log_ring_drain_sync();
        fflush(NULL);
        exit(DIED_RC);
    }
}

/* Which machine this run is, for appliance-init — it only sees the program end.  None = the Manager. */
static void note_running_machine(void)
{
    if (!getenv("OSA_APPLIANCE") || getenv("OSA_SEAT")) return;       /* (§multi: the supervisor writes it at the very end) */
    const char *m = getenv("OSA_MACHINE");
    unlink("/run/osa-machine");
    if (!m || !*m || getenv("OSA_MANAGER")) return;
    FILE *f = fopen("/run/osa-machine", "w");
    if (f) { fputs(m, f); fclose(f); }
}

/* §multi on bare metal — the folder that names this program in the table (one machine has one name, however it was started) */
static void take_seat(void)
{
    const char *in = getenv("OSA_INSTALL"), *m = getenv("OSA_MACHINE"), *mm = getenv("META_MOUNT");
    char d[700], s[700];
    if (!in || !*in) in = "";
    if (getenv("OSA_SETUP_ONLY") && getenv("OSA_FROM_MANAGER")) {              /* the Manager, showing a machine's Setup */
        snprintf(d, sizeof d, "%s/manager", in);
        snprintf(s, sizeof s, "%s/machines/%s", in, m ? m : "");
        runreg_enter_manager(d);
        runreg_note_setup(s);
    } else if (getenv("OSA_MANAGER")) {
        snprintf(d, sizeof d, "%s/manager", in);
        runreg_enter_manager(d);
        runreg_note_setup("");
    } else {
        if (m && *m) snprintf(d, sizeof d, "%s/machines/%s", in, m);
        else         snprintf(d, sizeof d, "%s", mm && *mm ? mm : "/PC");
        runreg_enter(d);
    }
    seat_start();
}

/* §multi on a desktop OS — the programs of one install folder in the table of what runs.
 * §one-mgr (2027-01-02 user) — one Manager per install folder, as on bare metal: a second one brings the first to the front and
 * ends.  Not «--start <machine>» (OSA_MANAGER_START): that one becomes the machine, beside the Manager or without it. */
static void take_desktop(void)
{
    const char *in = getenv("OSA_INSTALL"), *m = getenv("OSA_MACHINE"), *mm = getenv("META_MOUNT"), *st = getenv("OSA_MANAGER_START");
    char d[700], s[700], t[1024];
    if (getenv("OSA_MANAGER") && in && *in) {                                 /* one name for the folder, however it was given */
#ifdef _WIN32
        const BOOLEAN ok = osa_win_true_path(in, t, sizeof t) != 0;
#else
        char *r = realpath(in, NULL);
        const BOOLEAN ok = r && strlen(r) < sizeof t;
        if (ok) strcpy(t, r);
        free(r);
#endif
        if (ok && strcmp(t, in)) {
            setenv("OSA_INSTALL", t, 1);
            snprintf(d, sizeof d, "%s/manager", t);
            setenv("META_MOUNT", d, 1);
            in = getenv("OSA_INSTALL");
        }
    }
    if (!getenv("OSA_MANAGER") && !getenv("OSA_SETUP_ONLY")) {
        if (m && mm) runreg_enter(mm);                                       /* a machine */
        return;
    }
    if (!in || !*in || (st && *st)) return;
    snprintf(d, sizeof d, "%s/manager", in);
    if (!getenv("OSA_MANAGER")) {                                            /* the Manager, showing a machine's Setup */
        if (!getenv("OSA_FROM_MANAGER")) return;
        snprintf(s, sizeof s, "%s/machines/%s", in, m ? m : "");
        runreg_enter_manager(d);
        runreg_note_setup(s);
        return;
    }
    uint32_t pid = 0;
    if (!runreg_manager_there(d, &pid)) {
        runreg_enter_manager(d);
        runreg_note_setup("");
        if (!runreg_manager_there(d, &pid)) return;                          /* (two started in the same moment: one has the place) */
    }
#ifdef _WIN32
    osa_win_let_front(pid);
#endif
    runreg_request(d, RUN_REQ_SHOW);
    printf("[manager] the Manager of %s is open already (process %u) - its window to the front\n", in, pid);
    fflush(stdout);
    exit(0);
}

int main(void)
{
    seat_supervise();                /* §multi — bare metal: from here on a child of the supervisor */
    note_running_machine();
    if (getenv("OSA_SEAT")) take_seat();
    else if (getenv("OSA_REMOTE")) take_desktop();
    host_huge_self();   /* §huge-text — 코드·.bss 를 2 MB 페이지에 (링 0 VM 을 세우기 전) */
    /* Set when the meta fallback already ran the host-disk enumeration, so the
     * POST phase does not repeat it. */
    BOOLEAN host_storage_attached = FALSE;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
    sigaction(SIGBUS,  &sa, NULL);
    sigaction(SIGFPE,  &sa, NULL);   /* JIT 이 뒤에 자기 처리기를 덮어 건다 — 그것의 치명 경로가 여기로 온다 */
    sigaction(SIGILL,  &sa, NULL);

    /* §ring0 (DESIGN-JIT-RING0 단계 B1) — JIT_RING0=selftest: 링 0 런타임 VM 자체 시험만 돌리고 끝낸다. */
    {   const char *r0 = getenv("JIT_RING0");
        if (r0 && !strcmp(r0, "selftest")) { extern void ring0_selftest(void); ring0_selftest(); return 0; } }

    /* DBG_CLASSES=IO,PCI,042 — arm debug classes BEFORE anything runs.
     * The debug console can toggle classes at runtime, but it cannot be reached
     * during POST: the guest is already past the interesting window by the time
     * a key can be typed.  Tracing POST therefore used to mean editing the
     * default table in debug_printf.c and remembering to revert it — the exact
     * shape of instrumentation that gets left behind in the tree.  This makes it
     * a run-time knob instead, so no POST trace ever needs a source edit. */
    {
        const char *dc = getenv("DBG_CLASSES");
        if (dc) {
            char buf[128];
            size_t n = strlen(dc); if (n >= sizeof buf) n = sizeof buf - 1;
            memcpy(buf, dc, n); buf[n] = 0;
            for (char *tok = strtok(buf, ",; "); tok; tok = strtok(NULL, ",; ")) {
                int idx = debug_class_by_name(tok);
                if (idx >= 0) debug_class_set((dbg_class_t)idx, TRUE);
                else fprintf(stderr, "[dbg] unknown debug class '%s'\n", tok);
            }
        }
    }

    /* LOG_REPEATS=0 — stream every line instead of collapsing consecutive
     * identical ones.  The default (collapse) is what makes our log the same
     * kind of artefact as 86Box's, which is the only way the two axes diff
     * honestly; see src/tools/serial.c.  Turn it off when you want the raw
     * stream, e.g. to count how many times a poll loop actually spun without
     * reading a marker. */
    {
        const char *lr = getenv("LOG_REPEATS");
        if (lr && (*lr == '0' || *lr == 'n' || *lr == 'N'))
            serial_log_repeat_suppress(FALSE);
    }

    /* Latch the VMM time origin FIRST — every [boot-t] delta below is measured
     * from here.  Without this the origin was whatever code happened to read the
     * clock first, which after the display rework was the display-online line
     * itself, making its own "vmm+0 ms" vacuous exactly when it mattered. */
    host_boot_stamp_start();
    host_boot_stamp("vmm entry");
    host_clock_start();              /* the appliance's clock + TZ — before any thread (config/host_clock.h) */
    host_boot_stamp("clock set");

    /* §mgr-no-gpu (2026-11-24 user): the Manager boot leaves the GPU drivers unloaded
     * and draws on the firmware's screen (appliance-init MGR_GPU_DEFER).  A machine it
     * starts — this run, re-exec'd with the machine folder — brings them up now, the same
     * two phases /init runs on a machine boot (/etc/osa-gpu.sh), before the display
     * bring-up waits on GPU_PENDING.  Once: the variable goes, so a guest reset (re-exec)
     * or the way back to the Manager does not repeat it — the drivers stay loaded.
     * §mgr-gpu-list: the Manager itself asks for them (OSA_MANAGER_GPU) when This Computer
     * Only is opened — the monitors have names only on the GPU's own driver. */
    {
        const char *dg = getenv("OSA_GPU_DEFERRED"), *mg = getenv("OSA_MANAGER");
        const BOOLEAN asked = getenv("OSA_MANAGER_GPU") != NULL;
        unsetenv("OSA_MANAGER_GPU");
        if (dg && *dg && (asked || !(mg && atoi(mg) > 0))) {
            const char *assets = getenv("OSA_ASSETS");
            if (assets) setenv("BOOTD", assets, 1);
            pid_t gp = fork();
            if (gp == 0) {
                execl("/bin/busybox", "sh", "-c", ". /etc/osa-gpu.sh && osa_gpu_all", (char *)NULL);
                _exit(127);
            }
            int st = 0;
            if (gp > 0) waitpid(gp, &st, 0);        /* returns once the probes are started */
            unsetenv("OSA_GPU_DEFERRED");
            unsetenv("BOOTD");
            serial_printf("[gpu] deferred bring-up started (%a) — rc %d\n", asked ? "This Computer Only" : "machine from the Manager",
                          (INT64)(gp > 0 && WIFEXITED(st) ? WEXITSTATUS(st) : -1));
            host_boot_stamp("gpu: deferred bring-up started");
        }
    }

    /* §setup-novm — the Manager and Setup with no machine run no VM: they need not
     * open /dev/kvm (the remote Manager runs on a host user without the kvm group). */
    const BOOLEAN no_vm = (getenv("OSA_MANAGER") && atoi(getenv("OSA_MANAGER")) > 0)
                       || (getenv("OSA_SETUP_ONLY") && getenv("OSA_SETUP_NOVM"));
    /* §soft (DESIGN-WINDOWS-PORT §박스 러너 0a) — no hypervisor = the JIT alone on a backend that only holds state
     * (host/vcpu_soft.c).  OSA_NO_HV=1 forces it on a KVM host (the way to test it on the dev box).
     * ★Windows: after SETUP.INI (below) — WHPX fixes the partition's local-APIC mode before WHvSetupPartition, in
     *   global_init, and that needs the machine (§whpx-split · machine_get caches its first answer). */
#ifdef _WIN32
    goto vm_init_later;
vm_init_now:
#endif
    if (!no_vm) {
        extern BOOLEAN g_vm_soft;
        const char *nh = getenv("OSA_NO_HV");
        if (nh && nh[0] == '1') g_vm_soft = TRUE;
        else if (kvm_backend_global_init() != 0) g_vm_soft = TRUE;
        extern BOOLEAN g_vm_hv_known;
        g_vm_hv_known = TRUE;                   /* host_hv_present → (auto) engine shown = the one that runs */
        if (g_vm_soft)
#ifdef _WIN32
            /* Windows: no WHPX for the guest (the feature off · OSA_WHPX=0) — the JIT's ring-0 runtime VM is separate (its
             * own [ring0] lines).  «no hypervisor · no ring-0 VM» read as «WHPX did not attach» (user, 11-27). */
            serial_printf("[exec-mode] §soft: 게스트용 WHPX 없음 (%a — 까닭은 위 [whpx] 줄) — JIT 만 · 실행 중 엔진 전환 없음 · "
                          "JIT 의 링 0 VM 은 따로 ([ring0] 줄)\n",
                          (UINT64)(UINTN)(nh && nh[0] == '1' ? "OSA_NO_HV=1" : "못 세웠다"));
#else
            serial_printf("[exec-mode] §soft: 하이퍼바이저 없음 (%a) — JIT 만 · 링 0 VM 없음 · JIT 틈은 이름 붙여 멈춤\n",
                          (UINT64)(UINTN)(nh && nh[0] == '1' ? "OSA_NO_HV=1" : "KVM 을 못 열었다"));
#endif
    }
#ifdef _WIN32
    goto vm_init_done;
vm_init_later:
#endif

    /* Host timing must be live before the device models init (the ACPI PM timer
     * snapshots the TSC epoch in its init) and before the guest runs. */
    host_calibrate_tsc();
    host_boot_stamp("tsc calibrated");

    /* Start the timer wheel (DESIGN §2.4) before device init — pit/cmos/i8042/
     * acpi register their periodic callbacks during guest_machine_init.  Its
     * timerfd joins the host event poll set; bsp_only callbacks (guest IRQ
     * timers) run inline in the run loop's between-exit phase, AP-eligible ones
     * (audio) on worker threads. */
    timer_init();

    /* Read /SETUP.INI off the meta partition BEFORE allocating guest RAM, so the
     * configured size (ram_mb) is honored — and the display settings are ready
     * for the display bring-up below: pick_output() needs [display]
     * the monitor host pick to put the screen on the contracted monitor.
     *
     * ★Take the HANDED-IN mount first.  appliance-init (PID 1 = root) has already
     * mounted the boot disk's META partition and exported META_MOUNT, and prun
     * does the same with its tmpfs stage; meta_mount() prefers that path and
     * satisfies it with a stat(), touching no block device.  This used to sit
     * behind vmm_attach_storage_host() — 470 ms of enumerating every host disk —
     * purely because the call was written as meta_mount(vd) with a `vd &&`
     * guard, even though vd is unused once META_MOUNT is set.  A false
     * dependency, and it was the largest remaining item in front of the first
     * pixel: the kernel had the partition mounted before the VMM even started.
     *
     * The block-device FAT reader (FatFs over host_blockdev_read) stays as the
     * fallback for environments that hand us nothing; there it genuinely needs
     * the disk, so it keeps the old order. */
    /* §manager — its folder (install/manager/) need not exist yet on a fresh install. */
    if (getenv("OSA_MANAGER") && getenv("META_MOUNT"))
        (void)mkdir(getenv("META_MOUNT"), 0755);
    if (!EFI_ERROR(meta_mount(NULL))) {
        setup_cfg_init();   /* /SETUP.INI → ram_mb + postfx scale/CRT/AA policy */
    } else {
        vmm_attach_storage_host();
        host_storage_attached = TRUE;
        host_boot_stamp("host storage attached (no META_MOUNT — meta fallback)");
        host_disk_t *boot = NULL;
        for (UINTN i = 0; i < host_disk_count() && !boot; i++) {
            host_disk_t *h = host_disk_get(i);
            if (h && h->present && h->is_host_disk) boot = h;
        }
        if (!EFI_ERROR(meta_mount(boot)))
            setup_cfg_init();
    }
    host_boot_stamp("meta mounted + SETUP.INI read");
#ifdef _WIN32
    goto vm_init_now;                       /* the VM block above (§whpx-split) — then back here */
vm_init_done:
#endif

    if (getenv("OSA_MANAGER") && atoi(getenv("OSA_MANAGER")) > 0) {
        usbdev_recover(NULL);                /* §usb-pass — what a machine held goes back to this computer's drivers */
        return manager_main();
    }
    if (getenv("OSA_SETUP_ONLY") && getenv("OSA_SETUP_NOVM"))
        return setup_novm_main();

    const setup_cfg_t *cfg = setup_cfg_get();

    /* ★[axis] — this log's own identity, one line, as early as the machine is
     * known.  86Box already opens its log with emulator path + cfg path; ours
     * said nothing, so «are these two logs even comparable?» could only be
     * answered by opening both and guessing.  Measured cost of not having it
     * (2026-08-12): a day-old instrumented 86Box build and a run standing on the
     * PRODUCT machine were both compared against as if they were the axis they
     * claimed to be.  tools/io-axis-diff.py reads this line and says so first. */
    {   /* key=value 는 공백으로 나뉜다 — __DATE__ 의 공백을 그대로 두면 파서가
         * `build=Aug` 만 읽는다 (실측).  하이픈으로 눕혀 한 토큰으로 만든다. */
        char bstamp[40]; unsigned bn = 0;
        for (const char *q = __DATE__ " " __TIME__; *q && bn < sizeof bstamp - 1; q++)
            bstamp[bn++] = (*q == ' ') ? '-' : *q;
        bstamp[bn] = 0;
        serial_printf("[axis] ours build=%s machine=%s ram=%uM disk=%s\n",
                      bstamp, machine_get()->name,
                      (unsigned)(cfg ? cfg->ram_mb : 0),
                      getenv("OS_ADAPTER_DISK") ? getenv("OS_ADAPTER_DISK")      /* a boot image (appliance) */
                      : meta_mount_path()       ? meta_mount_path()              /* the machine folder */
                      : "(none)");
    }

    /* Guest CPU identity, chosen HERE — right after the config is read and well
     * before kvm_backend_create_vcpu / cpuid_program_kvm push the table into the
     * kernel.  The JIT resolves the table live, so selecting it later
     * would give one guest two different CPUs depending on the engine. */
    cpuid_select_profile(cfg ? cfg->cpu_model : CPUID_PROFILE_DEFAULT);
    {   extern BOOLEAN g_vm_soft; void kvm_backend_msr_filter_refresh(void);
        if (!g_vm_soft) kvm_backend_msr_filter_refresh(); }   /* C5 — msr_emu's set follows the part (P6 / P4) */
    /* ...and its clock, before the backend binds the guest TSC to it. */
    cpu_clock_select(cfg ? cfg->cpu_model : CPUID_PROFILE_DEFAULT, cfg ? cfg->cpu_mhz : 0);
    cpuid_bind_clock(cpu_clock()->mhz);   /* P4 brand string names the bin */
    cpu_timing_select(cfg ? cfg->cpu_model : CPUID_PROFILE_DEFAULT);   /* §pacer — 같은 부품의 타이밍 모듈 */

    UINTN ram_mb = (cfg && cfg->ram_mb) ? cfg->ram_mb : GUEST_RAM_DEFAULT_MB;
    if (ram_mb < GUEST_RAM_MIN_MB) ram_mb = GUEST_RAM_MIN_MB;
    if (ram_mb > GUEST_RAM_MAX_MB) ram_mb = GUEST_RAM_MAX_MB;
    UINTN ram_size = ram_mb << 20;
    if (cfg)
        printf("  [..] /SETUP.INI: ram=%u MiB stretch=%d scale=%d crt=%d aa=%d cert=%d\n",
               (unsigned)ram_mb, SHOWN_MON(*cfg).stretch_mode, SHOWN_MON(*cfg).scale_cap,
               SHOWN_MON(*cfg).crt_enabled, SHOWN_MON(*cfg).aa_enabled, cfg->post_mark[0] != 0);
    else
        printf("  [..] no /SETUP.INI — guest RAM %u MiB (default), default postfx\n",
               (unsigned)ram_mb);

    void *ram = MAP_FAILED;
#ifdef __linux__
    /* §ram-huge (12-16) — plain private memory with MADV_HUGEPAGE, as QEMU does: the nested page tables follow the host page
     * size, and distributions give 2 MB pages to private memory on request but not to shmem (Ubuntu: enabled = madvise ·
     * shmem_enabled = never), so the memfd below was always 4 KB.  XP on HV: 7-Zip -mx5 19.0 -> 17.4-18.1 s.  2 MB aligned, so
     * GPA and host address share the offset KVM needs for a large mapping.  No huge pages to be had = 4 KB, as before.
     * DONTFORK: a forked child must not turn the guest's pages into copy-on-write.
     * Only a vhost-user backend needs the RAM as an fd — a machine with one keeps the memfd.  GUEST_RAM_HUGE=0 = memfd always. */
    BOOLEAN want_fd = FALSE;
    for (int i = 0; cfg && i < SETUP_VHOST_USER_N; i++) if (cfg->vhost_user[i][0]) want_fd = TRUE;
    const char *huge = getenv("GUEST_RAM_HUGE");
    if (!want_fd && !(huge && *huge == '0')) {
        const size_t al = (size_t)2 << 20;
        uint8_t *raw = mmap(NULL, ram_size + al, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (raw != MAP_FAILED) {
            uint8_t *p = (uint8_t *)(((uintptr_t)raw + al - 1) & ~(uintptr_t)(al - 1));
            if (p > raw) munmap(raw, (size_t)(p - raw));
            if (p < raw + al) munmap(p + ram_size, (size_t)(raw + al - p));
            madvise(p, ram_size, MADV_DONTFORK);
            const int r = madvise(p, ram_size, MADV_HUGEPAGE);
            fprintf(stderr, "[mem] guest RAM %lu MB — private, huge pages %s\n", (unsigned long)(ram_size >> 20),
                    r == 0 ? "requested" : "not supported by this kernel (4 KB)");
            /* §a20-low (12-17) — the first 2 MB stay shared: the HV axis' A20 window (kvm.c §a20-alias) is a second mapping of these
             * pages, made by mremap(old_size = 0), which the kernel refuses on private memory.  All-private RAM silently put every
             * A20 toggle back on a memory-slot rebuild, which waits for the host's scheduler: HIMEM.SYS (thousands of toggles) sat
             * for minutes on a busy host.  Nothing lost: the VGA hole and the ROMs keep this range on 4 KB pages anyway. */
            if (ram_size >= al && mmap(p, al, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
                perror("[mem] shared low 2 MB");                /* not fatal: A20 toggles rebuild a slot, as before */
            else madvise(p, al, MADV_DONTFORK);
            ram = p;
        }
    }
    if (ram == MAP_FAILED) {   /* §v5 — a memfd, so a vhost-user backend can map the same RAM (host/vhost_user.c · SET_MEM_TABLE).
         * Same pages as MAP_SHARED | MAP_ANONYMOUS (both shmem) — only now there is an fd to hand over. */
        extern int g_guest_ram_fd;
        int mfd = memfd_create("osa-guest-ram", MFD_CLOEXEC);
        if (mfd >= 0 && ftruncate(mfd, (off_t)ram_size) == 0)
            ram = mmap(NULL, ram_size, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
        if (ram != MAP_FAILED) g_guest_ram_fd = mfd;
        else if (mfd >= 0) close(mfd);
    }
#endif
    if (ram == MAP_FAILED)
        ram = mmap(NULL, ram_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (ram == MAP_FAILED) return 1;
    {   /* GUEST_RAM_MLOCK=1 (12-12 · 조사용 · Win98 그림판 HV 오류) — 게스트 RAM 을 mlock.  호스트가 vm.compact_unevictable_allowed=0
         *   이면 kcompactd 가 이 페이지를 옮기지 않는다 (MMU 알림 → NPT 걷어냄이 사라짐).  기본 끔. */
        const char *e = getenv("GUEST_RAM_MLOCK");
        if (e && *e == '1') {
            int r = mlock(ram, ram_size);
            fprintf(stderr, "[mem] GUEST_RAM_MLOCK — %lu MB mlock %s\n", (unsigned long)(ram_size >> 20), r == 0 ? "ok" : strerror(errno));
            serial_printf("[mem] GUEST_RAM_MLOCK %s\n", r == 0 ? "ok" : "실패");
        }
    }
    {   extern BOOLEAN g_vm_soft;
        if (!g_vm_soft && kvm_backend_set_ram(ram_size, ram) != 0) return 1; }

    /* Stand up the guest physical memory model over the mmap'd RAM
     * (guest_mem_base / guest_pages[] / perms + the pmm pool) BEFORE the device
     * models init — i440FX captures ROM backing from guest_pages[] in its init
     * (DESIGN §5.4, host/kvm_mem.c).  host_kvm_mem_init sets g_guest_ram_mb from
     * this size, which cmos_init turns into SeaBIOS's RamSize. */
    host_kvm_mem_init(ram, ram_size);
    host_boot_stamp("guest RAM mapped");

    /* Allocate the render surfaces before the device models init — the VGA model
     * pre-renders into guest_surface in its init and the vga_render timer
     * callback writes it every frame (DESIGN §5.1 render_ctx TRANSFORM). */
    render_ctx_init();
    host_boot_stamp("render surfaces allocated");

    /* Register the host-clock present tick (DESIGN §2.4 / §5.1 present KEEP): it
     * composites guest_surface every frame and blits to the host display backend
     * (fb.c TRANSFORM — SDL in the dev-box, DRM-KMS in the product).  The timer
     * wheel is already live (timer_init above); the tick is AP-eligible so it
     * runs on its own worker thread and the display comes online there. */
    present_init();
    host_boot_stamp("present registered");

    /* (Meta partition + /SETUP.INI were read above, before the RAM allocation, so
     * the display settings/logo are already in hand and the POST screen draws
     * correctly scaled from the first frame — DESIGN §2.1 Y flow.) */

    /* Vintage POST screen (DESIGN §2.1 ②): the app draws an Award-style POST
     * checklist over the CPU render pipeline (present→compositor→postfx, all
     * software) while the host-device backends come up — the moment the user
     * feels "this is a 90s PC".  ui_boot_active() makes the compositor show
     * hypervisor_surface; each init group below stamps OK as it completes;
     * ui_boot_done() hands off to the guest screen.  Mirrors bare-metal host.c.
     * (On the appliance this renders to the firmware framebuffer until amdgpu is
     * up — the efifb→DRM output handoff is the next increment; postfx is software
     * so the same pipeline drives both targets.) */
    ui_init();               /* mode=BOOT + ui_boot_init().  The vintage POST is drawn
                              * AFTER the host-side init + the efifb->DRM promote below,
                              * so it renders on the GPU's DRM (§2.1); the efifb gap
                              * before that shows the kernel's own boot console
                              * (console=tty0, no splash).  The real ui_tick runs on the
                              * present worker but only drains its queue in BOOT. */

    /* Create the vCPU BEFORE guest_machine_init: device inits remap memory
     * windows through vcpu->ops (the VGA model maps the 0xA0000 VRAM window via
     * vm_remap_page), so the vCPU must already exist.  create_vcpu needs only
     * the VM + the initial CS:IP, not the device models. */
    vmm_entry_t e = vmm_guest_entry();
    memset(&g_vcpu, 0, sizeof g_vcpu);
    {   extern BOOLEAN g_vm_soft;
        extern int soft_backend_create_vcpu(vcpu_t *v, UINT16 cs_sel, UINT64 cs_base, UINT64 ip);
        if ((g_vm_soft ? soft_backend_create_vcpu(&g_vcpu, e.cs_sel, e.cs_base, e.ip)
                       : kvm_backend_create_vcpu(&g_vcpu, e.cs_sel, e.cs_base, e.ip)) != 0) return 1; }
    vcpu = &g_vcpu;

    /* Program the guest-visible CPUID now — create_vcpu no longer does it (the
     * table content is guest-owned, see guest/cpuid).  Before guest_machine_init
     * and the first vmrun. */
    cpuid_program_kvm(&g_vcpu);
    /* Power-on EDX = the part's signature.  KVM's own reset puts CPUID.1.EAX there,
     * or 0x600 when the table has no leaf 1 — i.e. "family 6" on a 486 that has no
     * CPUID at all (DESIGN-486-CLASS §5). */
    vcpu_set_gpr(&g_vcpu, VM_GPR_RDX, cpuid_reset_edx());

    /* Host input abstraction (§5.1 TRANSFORM, kbd_dev/mouse_dev KEEP) before the
     * device models: i8042_init (in guest_machine_init) registers its guest
     * drains against these, and the host input source (evdev / dev-box SDL)
     * feeds them.  Bare metal does this in host_init. */
    kbd_dev_init();
    mouse_dev_init();
    /* Single subscriber to kbd_dev/mouse_dev: hotkey detection + UI-vs-guest
     * routing (§5.1 input_router TRANSFORM).  MUST run before guest_machine_init:
     * i8042_init calls input_router_set_guest_drains, and input_router_init zeroes
     * the router struct (it registers the notify cbs) — so init first, then i8042
     * fills in the guest drains.  Bare metal does this in host_init. */
    input_router_init();
    /* Host network backend (§5.4 SLIRP user-mode net) before the device
     * models: ne2k_init (in guest_machine_init) queries it for the NIC MAC and
     * its rx poll drains it.  Bare metal does this in host_init.  It
     * stays down when the machine has no network card (§absent-dev). */
    host_net_init();
    host_boot_stamp("host init done (input + net)");

    /* Host-side init is done (input layer + network up; the host disks were scanned
     * early for the meta read).  Allow the efifb -> GPU DRM promote (§2.1 two-phase).
     * The POST below does NOT wait for it: it starts on efifb and the GPU takes over
     * partway through.  Its checklist is the GUEST-side bring-up — the host-side init
     * above already ran while the kernel console was still on screen. */
    /* Draw the TOP of the POST screen before the display exists.  present is a
     * no-op until fb.initialized, so these only fill hypervisor_surface — and
     * drm_bringup's paint-before-modeset then scans that out as the very first
     * pixel.  Doing it after the acquire meant the first ui_boot_present()
     * blocked on the promotion and the user stared at the near-empty bring-up
     * frame ("Press DEL" and nothing else) for seconds.
     *
     * ★Only down to the memory row, at zero.  A POST fills top to bottom, so
     * nothing below may exist yet: the counter has to be seen counting up and
     * reaching OK before the checklist under it appears.  Pre-composing the
     * whole screen would show lines that had not happened. */
    /* §post-redraw — the worker stays out while these are drawn.  A display that is already up here (a desktop
     * window: host/sdl_fb.c opens at ui_init — DRM only during the pump below) has the worker presenting, and a
     * present_frame landing between a draw and its dirty mark reset the mark: the header, the logo and the top of
     * the cert mark never reached the screen while the lines under them did (Windows, 2026-11-26).  Before any
     * display, the pause costs nothing (no present is in flight).  The whole surface is marked so the first present
     * after resume carries all of it. */
    present_pause_worker();
    ui_boot_draw_chrome();                      /* header + logo + cert mark */
    UINT32 post_row_mem = post_upper_layout_static();   /* chipset / CPU / Memory 0K */
    surface_dirty_mark(&hypervisor_surface, 0, hypervisor_surface.h);
    present_resume_worker();

    host_boot_stamp("POST header composed; entering display pump");

    /* The present pipeline only renders while the host poll set is being pumped, and
     * that doesn't start until the guest run loop (the timerfd wheel that drives the
     * present worker only ticks while we service the poll set; see timer_timerfd.c).
     * So pump it here until the display SETTLES — until we OWN an output (DRM
     * master + our own modeset on the connector /SETUP.INI gave us).  On the
     * appliance that is the firmware's simpledrm device within a tick or two, and
     * the GPU's device once its driver probes; both are acquired the same way, so
     * there is no earlier "framebuffer exists" state worth starting on.
     *
     * Drawing before we own the output was tried and reverted: /dev/fb0 belongs to
     * fbcon, so the POST interleaved with the kernel log, and the firmware — not
     * pick_output() — decides which monitor it lights, so on a multi-head machine
     * the POST landed on a screen meant for the log.
     *
     * (Waiting on host_display_in_splash() instead is the bug we hit: g_disp is
     * DISP_NONE at the start, so in_splash is false and the loop never runs.)
     * Bounded so a display that never comes up can't hang the boot. */
    for (int i = 0; i < 400 && !host_display_settled(); i++) {
        host_poll_events();
        usleep(16000);
    }

    /* The main thread now renders the POST synchronously (present_now); keep the
     * present worker out so its present_frame doesn't race these draws and drop a
     * frame's dirty marks — that intermittently dropped the chrome header/logos. */
    host_boot_stamp("display settled; POST already on screen");

    /* ---- Display warm-up hold (POST_WARMUP_MS) --------------------------
     *
     * A monitor that has had no signal since power-on is asleep, and it does not
     * start showing pixels the moment we modeset — it has to lock the link first.
     * Measured on the appliance (dual head, UEFI/GRUB drive monitor A, we get
     * monitor B, so B sees its first signal ever when amdgpu modesets): the whole
     * progressive part of the POST — the memory count-up and the checklist
     * appearing — lands inside that window, EVERY boot.  The user has never once
     * seen the counter move; the first frame their eyes get already has the
     * checklist on it.
     *
     * ★What is wrong is the START, not the speed.  Slowing the count-up down does
     * not fix it — it just means the monitor wakes mid-count and the first thing
     * seen is a half-filled number, which is a different screen and a worse one.
     * The vintage sequence has to be watched from 0K.
     *
     * So hold before starting it.  The frame already on the CRTC is the one
     * drm_bringup painted BEFORE its modeset — header + CPU + "Memory Test: 0K" —
     * so a monitor that wakes during the hold wakes onto exactly the right still
     * frame, and the count-up then runs in front of it.
     *
     * Pumped, not slept: input is drained only in host_poll_events, and a blind
     * usleep here would eat a DEL pressed in this window (the same bug the dwell
     * below documents).  DEL also cuts the hold short.
     *
     * Default 0 — this costs boot time and the right value is per-monitor, so it
     * is opt-in until Setup owns it.  Find it once with the count-up itself: at
     * the machine's real value the user sees 0K and then the number climbing.
     * (Zero cost alternative, if the boot time matters more than the knob: move
     * the host-disk enumeration ahead of the count-up so the wake window is
     * spent on work instead of on a hold.  That changes when the disk OK lands,
     * which is a separate decision — §fe4e889f says an OK means "this finished".) */
    {
        const char *w  = getenv("POST_WARMUP_MS");
        int         ms = w ? atoi(w) : 0;
        if (ms > 5000) ms = 5000;                  /* defensive clamp */
        /* ★Power-on only.  A guest reboot re-execs this process (host/reset.c)
         * with environ intact and REEXEC set; on that path the monitor has
         * been driven continuously and needs no warm-up, so holding would park a
         * "Memory Test: 0K" on a screen that is already showing — measured by the
         * user as "too long, and I can see the 0K".  The value that is right for
         * a cold boot (~2 s here) is exactly wrong for a reboot. */
        if (ms > 0 && ui_boot_hidden()) ms = 0;   /* §setup-no-post · §post-period — no POST to show */
        if (ms > 0 && getenv("REEXEC")) {
            host_boot_stamp("post: display warm-up skipped (reboot, monitor already awake)");
            ms = 0;
        }
        if (ms > 0) {
            for (int el = 0; el < ms && !early_del_was_pressed(); el += 16) {
                host_poll_events();
                usleep(16000);
            }
            host_boot_stamp("post: display warm-up hold done");
        }
    }

    present_pause_worker();
    ui_boot_present();               /* cheap: the screen is already correct */
    /* §setup-no-post: from the Manager's Settings… nothing is drawn (ui_boot hidden),
     * so the count-up would be ~0.5 s of a blank screen. */
    if (!ui_boot_hidden())
        post_memory_animate(post_row_mem);   /* counts up, finishes with OK */

    /* Only now does anything below the memory row exist — and when it does, the
     * pending lines appear AT ONCE.  They depict concurrent bring-up tasks, so
     * revealing them one at a time would describe a sequence that is not what the
     * screen is meant to say.  Their OKs then land in completion order rather than
     * list order — each is posted where its own work ends, which is the only thing
     * that makes that claim true and which this code did NOT do until 2026-08-16.
     *
     * ★The steps are not actually concurrent — they run one after another on this
     * thread — and that is a deliberate non-goal now.  On bare metal the waits
     * were irreducible hardware latency (USB enumeration, ATA IDENTIFY timeouts,
     * GOP mode probes) and overlapping them paid; the kernel does all of that
     * before we start, so what is left is ~560 ms of block-device enumeration and
     * ~40 ms of device-model construction.  Threading this path to save ~560 ms,
     * against real init-order dependencies (the ATA controller must exist before
     * the guest bind, fw_cfg after that), is a bad trade.  The DISPLAY is still
     * the honest one: several tasks, each reporting when it is done.
     *
     * ★The graphics-acceleration line is posted ONLY if there is such a step.  The
     * GPU renderer defaults on but can be turned off (POSTFX_GL=0); with it off
     * nothing is initialised and nothing is even probed, so listing the item would
     * announce work that never happens — and it would sit there reaching OK having done nothing, which is
     * the more misleading of the two.  host_display_accel_enabled() is the same
     * gate drm_gl_init uses, so the checklist cannot disagree with the renderer. */
    ui_boot_log_blank();
    ui_boot_log("Preparing Virtual Machine...");
    ui_boot_log_pending("  Initializing Virtual Device Backends");
    UINT32 post_row_backends = ui_boot_last_row();
    ui_boot_log_pending("  Scanning Host Disks");
    UINT32 post_row_disks = ui_boot_last_row();
    int post_want_gfx = host_display_accel_enabled();
    UINT32 post_row_gfx = 0;
    if (post_want_gfx) {
        ui_boot_log_pending("  Initializing Graphics Acceleration");
        post_row_gfx = ui_boot_last_row();
    }
    ui_boot_present();

    /* Enumerate the host disks NOW, under the "Scanning Host Disks" line that is
     * already on screen — which is also what that line is supposed to mean.  It
     * used to run before anything was displayed, so the checklist reported work
     * that had finished long before the user could see it, and its ~470 ms sat
     * in front of the first pixel for no reason (see the META_MOUNT note above).
     * Skipped when the meta fallback already did it. */
    if (!host_storage_attached) {
        vmm_attach_storage_host();
        host_storage_attached = TRUE;
        host_boot_stamp("host storage attached");
        present_pause_worker();
        ui_boot_late_pictures();                /* a POST logo on another volume */
        present_resume_worker();
    }
    /* ★OK HERE, not after the guest-side bind below.  The checklist claims
     * completion order (see the note above the pending lines), and it was not
     * delivering it: this line's work — enumerating the host's disks, ~560 ms —
     * finished FIRST, but its OK was posted after the backends line, so the two
     * always appeared together and the slower item looked like the faster one.
     * A user spotted it.
     *
     * What moved is only the report.  vmm_attach_storage_guest() stays where it
     * is (it needs the ATA controller guest_machine_init builds), and it is not
     * what this line names: it binds the GUEST topology, returns void, and can
     * report nothing.  "Scanning Host Disks" is the enumeration above — which is
     * what the comment right before it already said. */
    ui_boot_log_ok_at(post_row_disks);
    /* Install-folder boot (DESIGN-INSTALL-LAYOUT.md): appliance-init could mount the
     * host volume only read-only (Windows Fast Startup / hibernation / an unclean
     * shutdown leaves NTFS dirty) and says so in OSA_HOST_RO.  The machine still runs,
     * but nothing it writes can land — say that on the POST screen, where the user
     * looks, not only in the log. */
    {
        const char *ro = getenv("OSA_HOST_RO");
        if (ro && ro[0]) {
            serial_printf("[host-vol] ★read-only (%a) — nothing is saved; the guest's disk writes go to RAM (§ro-run)\n", ro);
            ui_boot_log("WARNING: This drive is READ-ONLY - nothing can be saved to it.");
            if (getenv("OSA_HOST_RO_RUN"))              /* asked already since power-on: only a reminder */
                ui_toast_show("Read-only drive - changes are lost when the PC turns off");
        }
    }
    ui_boot_present();
    host_boot_stamp("POST line OK: Scanning Host Disks");

    /* Build the guest-side emulated machine — the SAME device-model set the
     * bare-metal path stands up (DESIGN §5.3, guest/machine.c).  Host-agnostic
     * emulation (KEEP); the host I/O backends those devices talk to attach in
     * phase 4 (§5.4). */
    guest_machine_init();

    /* Place the firmware now that the vCPU exists (bios_init → SeaBIOS remaps
     * ROM pages through vcpu->ops). */
    vmm_load_guest(ram, ram_size);
    ui_boot_log_ok_at(post_row_backends);
    ui_boot_present();
    /* Stamped for the same reason the disks line above is: "the OKs land in
     * completion order" is a claim about ORDER, and reading the source is not
     * how you check one.  The boot timeline now shows both, so a future step
     * that slides back in front of its own report is visible. */
    host_boot_stamp("POST line OK: Initializing Virtual Device Backends");

    /* Wire the guest disk topology to the ATA controller (§5.4) — the host disk
     * was already registered early (vmm_attach_storage_host, for the meta read);
     * this is the guest-side bind, after guest_machine_init (the ATA controller
     * exists) and before the guest runs (CMOS geometry).
     *
     * ★NOT part of the "Scanning Host Disks" line — that one is reported OK
     * above, when the host enumeration it names actually finished.  This is
     * guest-side wiring with nothing to report. */
    /* MACHINE.INI [machine] id — the machine's identity (DESIGN-INSTALL-LAYOUT.md §배치).
     * The Manager writes it at New Machine; a folder without one (the harness's, an older
     * one) gets it here.  Not on a read-only volume. */
    {
        const char *mf = meta_mount_path();
        char id[64] = "";
        if (mf && !getenv("OSA_HOST_RO")) mgr_machine_id(mf, id, sizeof id, TRUE);
        else if (mf) mgr_machine_id(mf, id, sizeof id, FALSE);
        disk_pool_set_identity(id, meta_machine_name());     /* §pool-gen — who writes the disks */
        serial_printf("[machine] '%a' id %a · disk pool %a\n", meta_machine_name(),
                      id[0] ? id : "(none)", meta_pool_dir() ? meta_pool_dir() : "(none)");
    }

    vmm_attach_storage_guest();

    /* §pool-lock — a hard disk image another machine has open was left out of this
     * boot (disk.c bind_hdd_image).  Said on the POST screen and in a toast. */
    {
        const char *busy = disk_lock_refused();
        if (busy && busy[0]) {
            char l[96];
            const char *who = disk_lock_holder();
            if (who && who[0]) snprintf(l, sizeof l, "WARNING: %.30s is in use by \"%.24s\" -", busy, who);
            else               snprintf(l, sizeof l, "WARNING: %.40s is in use by another machine -", busy);
            ui_boot_log(l);
            ui_boot_log("  that hard disk is not attached this time.");
            snprintf(l, sizeof l, "%.48s is in use by another machine - not attached", busy);
            ui_toast_show(l);
            ui_boot_present();
        }
    }
    /* Rebuild the fw_cfg "bootorder" now that emu_disks exist.  build_bootorder
     * (inside guest_machine_init above) ran before disk_detect_all on the pivot
     * — its split host/guest storage phases attach disks only after the ATA
     * controller is up — so every priority entry resolved to NULL and the order
     * fell back to "primary master only", silently dropping floppy/CD boots.
     * Bare metal builds it correctly because vc.c runs disk_detect_all before
     * guest_machine_init.  This second pass (before the guest runs / SeaBIOS
     * reads fw_cfg at POST) maps the BIOS ids to their real OFW device paths. */
    fw_cfg_reload();

    /* Same priority, second consumer: a period BIOS (BIOS_ROM=) reads its boot
     * sequence out of CMOS, not fw_cfg, so publish the head of the list there
     * too.  Harmless for SeaBIOS — 0x3C is Award's register, SeaBIOS uses
     * 0x38/0x3D — and without it a BIOS_ROM= run ignored `priority` entirely. */
    {
        const boot_cfg_t *bc = boot_cfg_get();
        cmos_set_boot_sequence(bc && bc->priority_count ? bc->priority[0] : 0x80);
        /* LAST seeder wins: with a valid checksum a period BIOS uses the bytes
         * above instead of announcing "CMOS checksum error" and loading its own
         * defaults over them. */
        cmos_update_checksum();
    }

    /* §s3-carry — this image is an S3 wake (the last one re-exec'd from the guest's SLP_TYP=S3): RAM · shadow · host
     * bridge back, CMOS 0x0F = 0xFE.  After every device and the firmware are in place (they are the power-on state
     * the wake wants), before the guest runs.  guest/pm/s3.c. */
    const BOOLEAN s3_wake = pm_s3_resume_load();

    /* Graphics acceleration — a POST step like the others, and by far the slowest:
     * on hardware drm_gl_init measured 5.41 s pulling Mesa's dlopen half off META.
     * It used to run invisibly on the present worker while the main thread sat
     * blocked on the present guard, so the screen simply stopped with no
     * explanation.  Put the line up FIRST, then trigger the promotion and pump
     * until it reports back.  The wait is exactly as long; what changes is that
     * the screen now says what it is waiting for — and the OK lands when the
     * renderer is actually up, not before.
     *
     * Bounded (~19 s) so a promotion that never completes cannot hang the boot;
     * host_display_promoted() is also true on give-up, so the CPU-postfx fallback
     * ends the wait rather than running it out.  Its line is already on screen
     * (posted with the other two above); only the OK is pending.
     *
     * ★With the GPU renderer off (the default) this whole step is skipped — no
     * line, no promotion, no wait.  Skipping the WAIT is what makes that safe to
     * do silently: the expensive thing the POST was covering for is Mesa's dlopen,
     * and there is none.  The device move (firmware simpledrm -> GPU) is NOT
     * skipped — it is phase 1 of host_display_ensure and runs on the worker
     * ungated by the handoff (see the "does NOT wait for g_want_drm" note there),
     * which is exactly why the screen does not depend on this block. */
    if (post_want_gfx) {
        host_boot_stamp("gfx accel step: promote allowed");
        host_display_promote();
        for (int i = 0; i < 1200 && !host_display_promoted(); i++) {
            host_poll_events();      /* drives the worker -> host_display_ensure */
            usleep(16000);
        }
        ui_boot_log_ok_at(post_row_gfx);
        ui_boot_present();
        host_boot_stamp("gfx accel step: done");
    } else {
        host_boot_stamp("gfx accel step: skipped (GPU renderer off)");
    }

    /* The "now starting the VM" banner (bare-metal vc.c) — last boot-screen line
     * before the handoff to the guest. */
    ui_boot_log_blank();
    ui_boot_log("Starting OS Adapter Virtual Devices...");
    ui_boot_present();

    /* Arm guest-IRQ injection, then attach host event sources (§5.4). */
    guest_cpu_mark_runnable(TRUE);
    vmm_register_host_sources();

    /* Setup Timeout — minimum dwell so the completed vintage POST screen is
     * observable and the DEL->Setup window doesn't flash by (the steps above are
     * instant under QEMU / a fast GPU).  Seconds from /SETUP.INI [boot]
     * post_dwell_sec (default 1; Setup > Boot > Setup Timeout).  0 = hand off
     * immediately. */
    /* Hand rendering back to the present worker BEFORE the dwell, and PUMP the host
     * poll set during the dwell.  A blind usleep here serviced no input — so a DEL
     * pressed in the visible "Press DEL" window was never drained (input is drained
     * only in host_poll_events; the worker was paused), the early_del latch never
     * set, and Setup entry below silently failed.  Drain every ~16 ms and bail early
     * once DEL latches. */
    present_resume_worker();
    {
        int ms = cfg ? (int)cfg->post_dwell_sec * 1000 : 1000;
        if (ms > 30000) ms = 30000;          /* defensive clamp */
        if (ui_boot_hidden()) ms = 0;   /* §setup-no-post · §post-period — the dwell is for watching the POST */
        for (int el = 0; el < ms && !early_del_was_pressed(); el += 16) {
            host_poll_events();
            usleep(16000);
        }
    }

    ro_volume_ask();                             /* §ro-run — read-only host volume: run without saving? */

    /* §post-dump — POST_DUMP=<path>: the completed POST screen (hypervisor_surface)
     * as PPM, once, at the deterministic instant the dwell ends and before the guest
     * runs — a headless pixel audit of the boot UI (ui_boot draws via CPU into the
     * surface, independent of present/display). */
    {
        const char *dp = getenv("POST_DUMP");
        if (dp) {
            FILE *f = fopen(dp, "wb");
            if (f) {
                surface_t *s = &hypervisor_surface;
                fprintf(f, "P6\n%u %u\n255\n", s->w, s->h);
                for (UINT32 y = 0; y < s->h; y++)
                    for (UINT32 x = 0; x < s->w; x++) {
                        UINT32 px = s->pixels[(size_t)y * s->stride + x];
                        unsigned char rgb[3] = { (px >> 16) & 0xff,
                                                 (px >> 8) & 0xff, px & 0xff };
                        fwrite(rgb, 1, 3, f);
                    }
                fclose(f);
                printf("[POST] hypervisor_surface dumped to %s (%ux%u)\n",
                       dp, s->w, s->h);
            }
        }
    }

    /* Boot auto-load (experiment initial_state): before the guest runs and before
     * the boot UI, resume from the experiment's baked initial_state (SNAPINIT.BIN)
     * if present.  A successful load restores the FULL guest — CPU regs via
     * load_hw_state (a KVM vcpu ioctl, valid here on the vCPU thread before
     * KVM_RUN), plus the device models, guest RAM and VRAM — over the
     * firmware-entry state create_vcpu set above, so it SUPERSEDES the normal cold
     * boot.  loaded_from_snapshot then skips the boot UI; the broader
     * snapshot_load_occurred() (which also catches a manual load inside pre-VM
     * Setup) skips the sysconfig paint — both so the restored VRAM/RIP survive
     * (vc.c's R4 paint-overwrite hazard).
     *   NOTE: ACPI S4 (Hibernate) does NOT auto-load a snapshot here.  Per the
     * minimal-S4 design (user), S4 is a plain power-off (pm_s4_enter →
     * host_power_off) and the GUEST OS resumes itself from its own hiberfil on the
     * next normal boot — so there is no host hibernate slot to resume.  The
     * bare-metal vc.c's DEBUG slot-0 quick-snap branch is likewise omitted.
     *   Scope (this round): the LOAD side only.  The ini→SNAPINIT.BIN baking is a
     * later round (experiment-ini) — until then snapshot_initial_present() finds no
     * file, so a fresh image simply cold-boots. */
    BOOLEAN loaded_from_snapshot = FALSE;
    {
        EFI_STATUS ss = EFI_NOT_FOUND;
        BOOLEAN resume_paused = FALSE;
        if (snapshot_initial_present()) {
            printf("[SNAP] initial_state present — loading SNAPINIT.BIN\n");
            /* Freeze guest-virtual time across the ENTIRE resume window — the load
             * AND the device/UI setup that follows, up to the guest's first
             * instruction (tsc_pause_end just before vcpu_session).  Restored timer
             * deadlines (pit_snap_load etc.) are then relative to that first
             * instruction, not to load time: without this, the ~hundreds-of-ms of
             * unpaused setup makes the PIT deadline already due at resume, firing a
             * spurious IRQ0 that vectors away from the restored PC before it runs. */
            tsc_pause_begin();
            /* Also drop any async host-device IRQ (SDL input → PS/2 IRQ12/1, device
             * completions) that arrives during the load window — the guest is not
             * running, so it must resume with the RESTORED IRR unchanged, not with a
             * spurious pending IRQ the window-entry delivery would vector into an ISR
             * at gcount 0 (an appliance-vs-headless load-environment artifact that
             * corrupts snapshot repro).  tsc_pause only freezes the GUEST-clock PIT. */
            extern BOOLEAN g_pic_load_freeze; g_pic_load_freeze = TRUE;
            resume_paused = TRUE;
            ss = snapshot_load_initial();
        }
        if (ss == EFI_SUCCESS) {
            loaded_from_snapshot = TRUE;   /* resume_paused stays set → ended at vcpu_session */
            printf("[boot] resumed from snapshot — skipping boot UI + sysconfig paint\n");
        } else {
            if (resume_paused) { tsc_pause_end();   /* unpause before we report/leave */
                extern BOOLEAN g_pic_load_freeze; g_pic_load_freeze = FALSE; }
            if (ss != EFI_NOT_FOUND) {
                /* ★A start point was declared and we could not honour it — STOP.
                 *
                 * This used to fall back to a cold boot.  That is the quiet-divergence
                 * failure: SNAPINIT.BIN exists ONLY because an experiment .ini said
                 * `initial_state = …`, so the run continues and answers a question
                 * about a DIFFERENT guest moment than the one the .ini names, with
                 * nothing but one log line to say so.  Measured that exact trap: every
                 * pre-`cd38001d` snapshot is rejected on the PCI inventory hash (we
                 * moved Cirrus 0:02.0 → 0:09.0), and neopaint-fill.ini silently
                 * answered "Win3.1 boot screen" instead of "NeoPaint pre-fill".
                 *
                 * Safe to be fatal precisely because of that ONLY: an end-user install
                 * declares no initial_state, so make-machine-dir bakes no SNAPINIT.BIN
                 * and this branch is unreachable for them (checked: no master carries
                 * one; every image that does is built from an .ini that asked).
                 * EFI_NOT_FOUND — no file at all — stays the silent cold boot. */
                printf("\n"
                       "════════════════════════════════════════════════════════════\n"
                       "[boot] FATAL: initial_state declared but NOT restored (0x%llx)\n"
                       "       file : %s\n"
                       "       why  : see the [SNAP] Reject line just above.\n"
                       "       This experiment pins its start point with a snapshot;\n"
                       "       cold-booting would answer about a different guest\n"
                       "       moment.  Re-capture the snapshot under the current\n"
                       "       device set, or drop initial_state from the .ini.\n"
                       "════════════════════════════════════════════════════════════\n",
                       (unsigned long long)ss, META_PATH_SNAPSHOT "/SNAPINIT.BIN");
                return 1;
            }
        }
    }

    /* Pre-VM Setup entry (DESIGN §2.1, bare-metal vc.c): DEL pressed any time
     * during the POST/BOOT phase set the early_del latch (on_kbd_dev_key_event in
     * UI_MODE_BOOT).  Read it once here — after the host device backends + input
     * are up (so Setup is interactive) but before the guest takes over.  Setup
     * runs in pre-VM context (Save & Reset hidden) and exits via
     * UI_SETUP_EXIT_RUNNING, dropping the mode back to RUNNING.  FORCE_SETUP=1
     * forces entry without DEL (headless runs, osaenv.FORCE_SETUP=1 on the
     * appliance); a SELFTEST that starts inside Setup forces it too.
     * Skipped entirely behind an auto-load (vc.c: the boot UI is inside
     * `if (!loaded_from_snapshot)`) — a resumed guest goes straight to its
     * saved point, no Setup stop. */
    if (!loaded_from_snapshot) {
        const char *fs = getenv("FORCE_SETUP");
        if (early_del_was_pressed() || (fs && atoi(fs) > 0) || vmm_selftest_needs_setup()
            || getenv("OSA_SETUP_ONLY")) {
            early_del_clear();
            /* Display rule (§5.4, user): POST device-init is done, so the Setup
             * UI — like the guest — must render on the kernel's draw path (the
             * GPU's DRM on real HW), not CPU→efifb.  Promote at THIS POST→Setup
             * transition (the POST checklist screen gives way to Setup), exactly
             * as the POST→guest handoff below does; efifb stays confined to the
             * POST driver-init wait.  Idempotent if the guest path promotes again. */
            host_display_promote();
            ui_setup_set_pre_vm(TRUE);
            ui_setup_enter();
            ui_state_set_setup();   /* mode = SETUP; ui_layer() = HYPERVISOR_ONLY */
            /* Idle the main thread while the present worker drives ui_tick (input
             * → ui_setup → render) and the user drives Setup to an exit.  Accept
             * all Setup-family modes so opening a Layer-3 sub-app from Setup
             * doesn't end the loop early.  `sti; hlt` is ring-0 (bare-metal
             * vc.c); on the pivot block on the host poll set (§5.4) instead. */
            while (ui_mode_in_setup_family())
                host_pause_idle();
            ui_setup_set_pre_vm(FALSE);
            /* §manager-settings — opened from the Manager's Settings…: the machine
             * does not run; leaving Setup goes back (host_power_off → Manager). */
            if (getenv("OSA_SETUP_ONLY")) host_power_off();
        }
    }

    /* POST complete — hand off to the guest screen (compositor → guest_surface).
     * The efifb→DRM promote already happened up-front (after host-side init), so the
     * vintage POST rendered on the GPU's accelerated DRM and the guest continues
     * there; no resolution change rides the POST→guest transition now. */
    ui_boot_done();
    ui_leave_boot();          /* ui.c mode BOOT→RUNNING: ui_layer() now shows the
                               * guest screen + hotkeys (Ctrl+Alt+F12/Pause) arm.
                               * No-op if Setup already dropped us to RUNNING. */

    /* Paint the Award-style "System Configurations" table directly into the guest
     * VGA text buffer (0xB8000) before the guest runs — it survives SeaBIOS POST
     * (our SeaVGABIOS NOCLEAR patch) so the guest's output continues below it,
     * exactly as the bare-metal vc.c handoff does.  Skipped behind ANY snapshot
     * load this boot (snapshot_load_occurred = the auto-load above OR a manual
     * load inside pre-VM Setup): the load already set the target VRAM, so a
     * paint over it would corrupt the restored screen (vc.c R4 hazard). */
    if (!snapshot_load_occurred() && !s3_wake)   /* §s3-carry — the OS's screen, not a POST table */
        sysconfig_paint_screen();

    /* JIT 의 한 번짜리 초기화(스텁 굽기 · 자기 검사)는 게스트의 첫 명령 «전» —
     * 첫 JIT 진입에 미루면 그 시간이 게스트 시계에 흘러 PIT 틱이 IF=0 아래 래치된다
     * (jit_ensure 의 주석). */
    host_boot_stamp("pre-guest: jit_ensure in");   /* §boot-gap (12-07) — HYBRID 판에서 가끔 게스트 시작 전 3.7–5.3 s */
    { extern void jit_ensure(void); jit_ensure(); }
    host_boot_stamp("pre-guest: jit_ensure out");

    /* End the resume-window guest-clock freeze (see the tsc_pause_begin above):
     * guest-virtual time resumes exactly as the guest starts executing, so a
     * restored PIT/RTC deadline is a full period out from here, not already due. */
    if (loaded_from_snapshot) { tsc_pause_end();
        extern BOOLEAN g_pic_load_freeze; g_pic_load_freeze = FALSE; }

    /* TRAP=resume/...: after a snapshot load, fire the resume trap BEFORE the
     * guest's first instruction.  Gives a DETERMINISTIC time origin —
     * "snapshot-load done, nothing has run yet" — which cold boot cannot: you
     * never know exactly when boot finished.  Default action `con` leaves the
     * guest paused at the vcpu_run pause gate in the live UI console (confirm
     * with `shot`, inspect `regs`/`mem`, arm `log <class>`, then Esc/`cont`).
     * `snap` here is meaningless (re-saves the just-loaded snapshot).
     * (Unified trap family — docs/debug/DESIGN-TRAP.md.  Was BREAK_AT_RESUME.) */
    if (loaded_from_snapshot)
        trap_event(TRAP_RESUME);

    /* Tools ▶ Input & Output Macro (docs/host/DESIGN-MACRO.md) — reads MACRO/ and starts its thread when there is a
     * rule (none: nothing at all).  Before the pin, so the engine thread is not born on the vCPU's core. */
    { extern void macro_init(BOOLEAN); macro_init(loaded_from_snapshot); }

    /* §vcpu-pin — vCPU 스레드(이 스레드)에 코어 하나, 나머지 스레드는 그 밖 코어로 (`host/cpu_pin.c`). */
    { extern void host_vcpu_pin_start(void); host_vcpu_pin_start(); }
    host_boot_stamp("pre-guest: vcpu pinned");

    /* Run the guest for the VM's lifetime (DESIGN §2.1 / §2.3). */
    int rc = (int)vcpu_session();
    machine_died();
    return rc;
}
