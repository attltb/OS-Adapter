/*
 * host/reset.c — Linux/KVM power-management reset backend.
 *
 * DESIGN-POWER-MANAGEMENT §«Reset 강도 — 두 층만»: reset strength is two layers only — CPU-INIT
 * (SOFT, handled in the run loop by vc_do_reset → reset_cpu) and a UEFI-level
 * reset that "re-runs the whole app, boot screen from the start".  The in-app
 * device-only reset (the old vc_do_reset(HARD)) was deliberately rejected — it
 * skips the boot screen / full POST, which breaks the period-PC UX.
 *
 * On bare metal the UEFI-level reset is ResetSystem(EfiResetWarm/Cold) — the
 * firmware re-launches our EFI app from scratch (acpi_pm.c).  The faithful
 * Linux/KVM equivalent of "re-run the whole app" is to re-exec the VMM process:
 * a fresh process re-creates the VM, re-inits every device, re-loads SeaBIOS
 * (so HaveRunPost = 0 → a real POST, not a resume), and re-runs the boot UI.
 * This sidesteps all in-process re-init hazards (KVM_CREATE_VM twice, double
 * timer registration, stale SeaBIOS resume state) and matches the design's
 * "boot screen from the start" intent exactly.
 *
 * Reached from the reset router: 0xCF9 RCPU=1 (SeaBIOS hard reboot) and a guest
 * triple fault map to warm; Setup "Save & Reset" maps to cold.  A guest SOFT
 * reset (0xFE / 0xCF9 RCPU=0) does reset_cpu only; SeaBIOS then sees HaveRunPost
 * set, fails to resume, and escalates to a 0xCF9 RCPU=1 hard reboot — landing
 * here — exactly as on real hardware + bare metal.
 *
 * Linux-only; the EFI build filters this file out and uses acpi_pm.c instead.
 *
 * Known limitation (acceptable for a reboot): execv inherits open fds, so the
 * old /dev/kvm + SDL/DRM handles leak until the kernel reclaims them on the next
 * natural close; a window backend re-creates its surface.  A future appliance
 * round can mark them CLOEXEC.
 */
#include <stdio.h>
#include "guest/cmos/cmos.h"   /* cmos_flush_if_dirty — battery-backup on reset */
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <pthread.h>
#include "tools/timer.h"   /* timer_hw_prepare_exec — §exec-safe */
#include "tools/serial.h"  /* serial_log_flush — E9 줄 버퍼 */

extern char **environ;   /* preserved across execv → OS_ADAPTER_DISK etc. survive */

/* Declarations match driver/acpi_pm.h (hand-declared to avoid pulling the EFI
 * ACPI headers into this Linux-only translation unit). */
void host_reset_warm(void);
void host_reset_cold(void);
void host_power_off(void);
void host_enter_s3(void);

/* host/drm.c §vt-graphics puts the VT back in KD_TEXT; the window tiers have no VT */
__attribute__((weak)) void host_vt_text_restore(void) {}
void seat_quit(void);                    /* host/seat.c — another program lights the screen before this one goes */

static void reexec_app(const char *why)
{
    /* Battery-backup: the re-exec replaces this image, so anything the guest
     * wrote into NVRAM has to reach the disk NOW or it never will.  A period
     * BIOS reboots straight out of its own "Save & Exit Setup" — that reset
     * IS this path. */
    { extern void runreg_resetting(void); runreg_resetting(); }   /* §multi — back in a moment (its disks are let go meanwhile) */
    cmos_flush_if_dirty();
    /* §vidcap — the recording's file is finished (Cues · Duration), not cut off by the image swap.
     * After a reset the next image starts a new file (vidcap_carry below · DESIGN-VIDEO-CAPTURE §7.1). */
    { extern void vidcap_shutdown(const char *why); vidcap_shutdown(why); }
    { extern void hyb_rec_dump(const char *why); hyb_rec_dump(why); }   /* §hyb-rec — Hybrid 판정 기록 */
    /* §disk-async — 큐에 남은 디스크 쓰기가 execve 에 사라지지 않게 (작업자 스레드는 이미지와 함께 죽는다). */
    { extern void disk_io_drain(void); disk_io_drain(); }
    /* §pool-gen — the images' .osaw: closed cleanly (size · mtime · open_by cleared). */
    { extern void disk_pool_close_all(void); disk_pool_close_all(); }
    { extern void fs_box_release_all(void); fs_box_release_all(); }   /* §box-picker — the box's own mounts */
    /* §copy-disk — a disk image copy on its worker thread would die half-written with the image. */
    { extern void mgr_copy_disk_drain(void); mgr_copy_disk_drain(); }

    /* §log-ring — 링에 남은 줄(리셋 원인 `[RESET SRC]` 가 바로 그것이다)을 먼저 내보낸다.  execve 는 링을
     * 들고 가지 않는다 — 빠뜨리면 «왜 리셋됐나» 가 로그에서 늘 사라진다 (crash_handler 와 같은 이유). */
    { extern void log_ring_drain_sync(void); log_ring_drain_sync(); }
    /* 클래스 트레이스 포트 — 접힌 반복 표식까지 내보내고 닫는다 (새 이미지가 같은 포트를 다시 연다). */
    serial_log_flush();
    serial_hw_bulk_close();

    fprintf(stderr, "[reset] %s — re-exec the VMM (full app restart, fresh POST)\n", why);

    /* §exec-safe — execve 는 **마스크와 pending 은 보존**하고 **disposition 만
     * SIG_DFL 로 되돌린다**.  그래서 우리가 핸들러를 건 신호는, 새 이미지가 그
     * 핸들러를 다시 걸기 전 창에 하나만 배달돼도 «기본 동작 = 종료» 로 프로세스를
     * 죽인다 — 게스트 재부팅 순간에, 로그 한 줄 없이.
     *
     * 실측 2026-08-17: Win95 설치의 파티션 생성 후 재부팅에서 사용자가 밟았고
     * (`exit=166` = 128 + SIGRTMIN+4 = KVM 선점 신호), 헤드리스로 결정적 재현했다.
     * 리셋은 jit 창 **안**에서 나온다(게스트의 0xCF9 쓰기 = jit_enter/leave 브래킷
     * 사이)— 거기서는 선점 신호가 배달 가능하게 UNBLOCK 돼 있다.  그 상태로 exec 하면
     * execve 창 안에서 걸린 신호 하나가 새 이미지를 죽인다.
     *
     * ∴ 넘기기 전에 **소스를 끄고 마스크로 창을 닫는다**.  받는 쪽은 핸들러를 먼저
     * 걸고 나서 언블록하므로(timer_timerfd.c preempt_timer_init) 넘어간 pending 은
     * 안전하게 핸들러로 간다. */
    timer_hw_prepare_exec();

    /* 같은 규칙의 나머지 절반.  이 프로세스가 disposition 을 바꾸는 신호는 선점
     * 신호 말고 셋 더 있다(host/vmm_test.c): SIGUSR1(스크린샷)·SIGUSR2(키 주입)·
     * SIGALRM(런 길이 워치독).  셋 다 기본 동작이 «종료» 라 같은 창에서 같은 식으로
     * 죽일 수 있다 — 헤드리스 하니스가 재부팅 순간에 `shot` 을 보내면 그렇게 된다.
     *   · SIGALRM 은 소스가 우리 자신이라 그냥 끈다.
     *   · SIGUSR1/2 는 소스가 바깥(prun)이라 끌 수 없으므로 블록해서 넘긴다.
     *     새 이미지는 핸들러를 건 직후 이 셋을 언블록한다(vmm_test.c §exec-safe).
     *     ★그 언블록이 없으면 재부팅 뒤 헤드리스 `shot`/`cmd` 가 조용히 죽는다. */
    alarm(0);
    {
        sigset_t s;
        sigemptyset(&s);
        sigaddset(&s, SIGUSR1);
        sigaddset(&s, SIGUSR2);
        sigaddset(&s, SIGALRM);
        pthread_sigmask(SIG_BLOCK, &s, NULL);
    }

    /* §exec-safe 게이트.  위 두 블록은 «우리가 핸들러를 건 신호» 를 손으로 적은
     * 목록이고, 손으로 적은 목록은 다음 핸들러가 생기면 조용히 낡는다
     * ([[a_copy_of_the_machine_rots_silently]]).  그래서 목록이 아니라 **커널에
     * 물어서** 검사한다: disposition 이 SIG_DFL/SIG_IGN 이 아닌 것(= 누군가 핸들러를
     * 건 것)을 훑어 마스크에 블록돼 있는지 본다.
     *
     * 단 «핸들러가 있다» 가 곧 «위험» 은 아니다.  위험한 것은 **일상적으로 발생하는
     * 신호인데 기본 동작이 종료** 인 경우다.  아래 셋은 원리적으로 그 부류가 아니라
     * 제외한다 — 안 그러면 게이트가 매 재부팅마다 5줄씩 울고, 우는 게이트는 곧
     * 아무도 안 읽는 게이트가 된다:
     *   · 동기 폴트(SEGV/BUS/FPE/ILL/TRAP/SYS/ABRT) — 「일상적」이 아니고, 핸들러가
     *     사라진 뒤의 기본 동작(종료)이 오히려 옳다.
     *   · 종료 요청(INT/TERM/HUP/QUIT) — 기본 동작이 곧 의도다.  여기서 막으면
     *     재부팅 뒤 Ctrl-C 가 안 듣는 새 버그가 된다.
     *   · glibc 예약 RT(SIGRTMIN..+2) — libc 내부용이고 exec 뒤 libc 가 다시 건다.
     * 남는 것이 정확히 «우리가 이벤트로 쓰는 신호» 다.  (SDL·FluidSynth 등이 건
     * 핸들러도 앞 두 부류라 여기서 걸러진다 — 실측으로 6·7·11·15·36 이었다.)
     *
     * 검사만 하고 자동으로 막지는 않는다.  받는 쪽에서 풀어 주지 않는 신호를 여기서
     * 막으면 «영원히 블록» 이라는 다른 버그가 된다(실측: 언블록을 빼자 재부팅 뒤
     * 헤드리스 `shot` 이 조용히 죽었다).  cold path — 재부팅당 sigaction 수십 회. */
    {
        static const int not_routine[] = {
            SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGTRAP, SIGSYS, SIGABRT,
            SIGINT,  SIGTERM, SIGHUP, SIGQUIT,
        };
        sigset_t mask;
        sigemptyset(&mask);
        pthread_sigmask(SIG_BLOCK, NULL, &mask);

        for (int sig = 1; sig <= SIGRTMAX; sig++) {
            struct sigaction cur;
            int skip = (sig == SIGKILL || sig == SIGSTOP)
                    || (sig >= SIGRTMIN && sig <= SIGRTMIN + 2);
            for (unsigned i = 0; !skip && i < sizeof not_routine / sizeof *not_routine; i++)
                skip = (sig == not_routine[i]);
            if (skip) continue;
            if (sigaction(sig, NULL, &cur) != 0) continue;
            if (cur.sa_handler == SIG_DFL || cur.sa_handler == SIG_IGN) continue;
            if (sigismember(&mask, sig)) continue;
            fprintf(stderr, "[reset] ★ signal %d 은 핸들러가 걸려 있는데 exec 를 "
                            "블록 없이 넘는다 — execve 가 disposition 을 SIG_DFL 로 "
                            "되돌리므로 새 이미지가 이 신호로 죽을 수 있다 "
                            "(§exec-safe: 여기서 블록 + 핸들러 건 뒤 언블록)\n", sig);
        }
    }

    /* The printer is a box of its own on the real desk; ours ends with the process.
     * Whatever it holds goes out first — the page in it, the PDF, the host print
     * (DESIGN-SERIAL-LPT §8.1).  atexit does not run on exec / _exit. */
    { extern void prt_escp_shutdown(void); prt_escp_shutdown(); }
    serial_log_flush();   /* ★게스트 E9 «줄 버퍼» 까지 — 개행 직후 트리플 폴트하면 마지막 줄이
                           *   여기서만 나간다 (tcpuiret 골든 레그의 `[testcpu] end`, 2026-09-12) */
    fflush(NULL);   /* flush all streams before the image is replaced */

    /* ★Tell the next image that it is a REBOOT, not a power-on.  environ survives
     * execv, so this is the one channel that crosses the image swap.
     *
     * The POST's display warm-up hold (vmm_main, POST_WARMUP_MS) exists
     * because a monitor that has had no signal since power-on takes ~2 s to lock
     * its link, and the whole animated part of the POST lands inside that window.
     * A reboot does not pay that: the monitor has been driven continuously, so
     * holding there just parks a "Memory Test: 0K" on a screen that is already
     * showing.  Skip it on this path — the guest reboot should feel immediate. */
    setenv("REEXEC", "1", 1);
    { extern void host_vol_flush(void); host_vol_flush(); }   /* §host-vol — a change of the last second */
    { extern void host_display_carry(void); host_display_carry(); }   /* §screen-keep */
    { extern void host_vcpu_pin_release(void); host_vcpu_pin_release(); }   /* §vcpu-pin — exec 이 부른 스레드의 코어 지정을 물려준다 */

    host_vt_text_restore();
#ifdef _WIN32
    { extern void timer_hw_exec_quiet(void); timer_hw_exec_quiet(); }        /* §exec-quiet */
#endif
    char  self[] = "/proc/self/exe";
    char *argv[] = { self, NULL };
    execv(self, argv);          /* environ inherited; does not return on success */

    perror("[reset] execv failed");
    _exit(1);
}

/* Warm: guest-initiated reboot (0xCF9 RCPU=1 / triple fault).  On bare metal the
 * firmware fast-path skips some init; on the pivot warm and cold are the same
 * full re-exec (there is no separate fast firmware path). */
/* §vidcap — a recording goes on after a reset, in a new file (DESIGN-VIDEO-CAPTURE §7.1 · user
 * 2026-11-22): the next image starts it again (ui.c vidcap_tick).  Not on power off. */
static void vidcap_carry(void)
{
    extern BOOLEAN vidcap_active(void);
    if (vidcap_active()) setenv("OSA_VIDCAP_RESUME", "1", 1);
}

void host_reset_warm(void) { vidcap_carry(); reexec_app("warm reset"); }

/* Cold: user-initiated (Setup "Save & Reset"). */
void host_reset_cold(void) { vidcap_carry(); reexec_app("cold reset"); }

/* §host-end (2026-12-27) — the program ends from outside the guest: its window was closed (or SIGTERM — SDL turns it into
 * that), or the desktop went away under it (a logout).  Any thread may call it, several at once.  The guest's CPU still
 * runs, as at a pulled plug — so the images' .osaw stay «open» (disk_pool.c: its writes are already counted; closing them
 * now, with a write still to come, would read as «changed outside» next time).
 * One thread does it; the others wait here for the end.  ALARM: whatever a step waits for (a lock the lost display's
 * thread holds), the process is gone — and its lock on the disk images with it — after 10 s. */
static void end_overdue(int sig)
{
    (void)sig;
    static const char m[] = "\n[end] a step did not finish - leaving without it\n";
    (void)!write(2, m, sizeof m - 1);
    _exit(0);
}
void host_end(const char *why)
{
    static int taken;
    static pthread_t who;
    static volatile int who_set;
    if (__atomic_exchange_n(&taken, 1, __ATOMIC_ACQ_REL)) {
        if (__atomic_load_n(&who_set, __ATOMIC_ACQUIRE) && pthread_equal(who, pthread_self())) _exit(0);   /* a step came back here */
        for (;;) usleep(100000);
    }
    who = pthread_self();
    __atomic_store_n(&who_set, 1, __ATOMIC_RELEASE);
    signal(SIGALRM, end_overdue);
    {
        sigset_t s;
        sigemptyset(&s);
        sigaddset(&s, SIGALRM);
        pthread_sigmask(SIG_UNBLOCK, &s, NULL);
    }
    alarm(10);
    printf("\n[sdl] %s — ending run\n", why);
    seat_quit();                                                       /* §multi */
    { extern void runreg_leave(void); runreg_leave(); }                /* §multi — turned off, not a crash */
    cmos_flush_if_dirty();
    { extern void disk_io_drain(void); disk_io_drain(); }              /* §disk-async — writes the guest was told are done */
    { extern EFI_STATUS meta_log_flush(void); meta_log_flush(); }
    { extern void vidcap_shutdown(const char *why); vidcap_shutdown(why); }   /* §vidcap */
    { extern void hyb_rec_dump(const char *why); hyb_rec_dump(why); }  /* §hyb-rec */
    { extern void log_ring_drain_sync(void); log_ring_drain_sync(); }  /* §log-ring — before _exit */
    { extern void usb_host_give_back(void); usb_host_give_back(); }    /* passed-through devices: the desktop's drivers again */
    { extern void prt_escp_shutdown(void); prt_escp_shutdown(); }      /* §8.1 — the page in the printer */
    { extern void fs_box_release_all(void); fs_box_release_all(); }    /* §box-picker */
    fflush(NULL);
    host_vt_text_restore();
    _exit(0);
}

/* Guest → host power off: the guest wrote PM1_CNT SUS_EN with SLP_TYP = our
 * DSDT's _S5 value (0 — soft-off; _S3 = 1, _S4 = 2), or the host
 * power button was pressed with no ACPI OS to handle the SCI (piix4_acpi legacy
 * path), or the 4 s PWRBTN# override fired.  On bare metal this is
 * ResetSystem(EfiResetShutdown); the emulated PC vanishing = our process ending,
 * so the pivot equivalent is to exit the VMM.  (A PID1 appliance would instead
 * reboot(RB_POWER_OFF) to power the host box down; a plain exit is the dev-box
 * form.)  Does not return. */
void host_power_off(void)
{
    { extern EFI_STATUS meta_log_flush(void); meta_log_flush(); }   /* the whole run's log in the machine's folder (HOSTLOG.TXT) — bare metal has no other */
    /* §manager-return — a machine the OS Adapter Manager started goes back to the
     * Manager when it powers off (ui_manager.c start_machine set OSA_FROM_MANAGER and
     * kept the Manager's own META_MOUNT in OSA_MANAGER_META).  One booted straight
     * from its GRUB entry has neither, and powers off as before (the appliance then
     * turns the box off).  The same image swap a reboot uses — the guest's state is
     * flushed exactly as on a reset. */
    const char *mm = getenv("OSA_FROM_MANAGER") ? getenv("OSA_MANAGER_META") : NULL;
    if (mm && *mm) {
        setenv("META_MOUNT", mm, 1);
        setenv("OSA_MANAGER", "1", 1);
        if (getenv("OSA_MACHINE"))                 /* the Manager selects it again */
            setenv("OSA_MANAGER_LAST", getenv("OSA_MACHINE"), 1);
        {   char v[1024]; const char *e = getenv("OSA_MACHINE_ENV");   /* §machine-env — the machine's own settings end with it */
            snprintf(v, sizeof v, "%s", e ? e : "");
            for (char *sv, *n = strtok_r(v, " ", &sv); n; n = strtok_r(NULL, " ", &sv)) unsetenv(n);
            unsetenv("OSA_MACHINE_ENV"); }
        unsetenv("OSA_POOL");
        unsetenv("OSA_MACHINE");
        unsetenv("OSA_FROM_MANAGER");
        unsetenv("OSA_SETUP_ONLY");
        unsetenv("OSA_SETUP_NOVM");
        unsetenv("OSA_MANAGER_META");
        reexec_app("power off -> back to OS Adapter Manager");
    }
    seat_quit();                                          /* §multi */
    { extern void runreg_leave(void); runreg_leave(); }   /* §multi */
    { extern void vidcap_shutdown(const char *why); vidcap_shutdown("power off"); }   /* §vidcap — finish the file */
    { extern void hyb_rec_dump(const char *why); hyb_rec_dump("power off"); }   /* §hyb-rec */
    { extern void log_ring_drain_sync(void); log_ring_drain_sync(); }   /* §log-ring — _exit 앞에 */
    { extern void prt_escp_shutdown(void); prt_escp_shutdown(); }      /* §8.1 — jobs out before _exit */
    { extern void host_vol_flush(void); host_vol_flush(); }           /* §host-vol */
    { extern void mgr_copy_disk_drain(void); mgr_copy_disk_drain(); }   /* §copy-disk */
    { extern void disk_pool_close_all(void); disk_pool_close_all(); }   /* §pool-gen — before _exit */
    { extern void fs_box_release_all(void); fs_box_release_all(); }   /* §box-picker — the box's own mounts */
    fprintf(stderr, "[power] guest soft-off (ACPI S5 / PWRBTN legacy) — "
                    "VMM exiting (emulated machine powered off)\n");
    fflush(NULL);
    host_vt_text_restore();
    _exit(0);
}

/* Guest ACPI S3 (suspend-to-RAM): pm_s3_enter calls this to actually sleep the
 * host before it redirects the guest vCPU to its FACS waking vector.  A true S3
 * experience (the appliance sleeps low-power and wakes instantly) cannot be faked
 * in software — only the kernel can suspend the physical box.  On the pivot that
 * is a write of "mem" to /sys/power/state, which blocks until the host resumes;
 * pm_s3_enter then does the guest-side wake (FWV redirect), so the guest OS wakes
 * only after the host is back.
 *
 * Gated OFF unless OS_ADAPTER_REAL_HOST_SLEEP is set — appliance-init exports it;
 * a dev run leaves it unset so it never suspends the developer's workstation. */
void host_enter_s3(void)
{
    if (!getenv("OS_ADAPTER_REAL_HOST_SLEEP")) {
        fprintf(stderr, "[S3] host suspend gated off (set OS_ADAPTER_REAL_HOST_SLEEP=1 "
                        "to really sleep the host); guest-side FWV redirect only\n");
        return;
    }
    { extern unsigned char seat_others(void);             /* §multi — the others run on: this machine only naps */
      if (seat_others()) { fprintf(stderr, "[S3] other programs run: the computer stays awake\n"); return; } }
    fprintf(stderr, "[S3] suspending host: echo mem > /sys/power/state …\n");
    fflush(NULL);
    int fd = open("/sys/power/state", O_WRONLY | O_CLOEXEC);
    if (fd < 0) { perror("[S3] open /sys/power/state"); return; }
    ssize_t w = write(fd, "mem\n", 4);   /* blocks until the host resumes */
    if (w < 0) perror("[S3] write /sys/power/state");
    close(fd);
    fprintf(stderr, "[S3] host resumed from suspend\n");
}
