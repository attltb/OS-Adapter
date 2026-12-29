#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <limits.h>
#include <unistd.h>

#include <86box/86box.h>
#include <86box/plat.h>
#include <86box/plat_dynld.h>
#include <86box/cdrom.h>
#include <86box/version.h>
#include <86box/video.h>
#include <86box/osa_snap.h>
#include <86box/mouse.h>       /* mmove / mbutton — relative motion injection */

#include "sdl_monitor.h"

#if ENABLE_READLINE
static char *(*f_readline)(const char *)          = NULL;
static int (*f_add_history)(const char *)         = NULL;
static void (*f_rl_callback_handler_remove)(void) = NULL;

static void *libedit_handle       = NULL;
static dllimp_t libedit_imports[] = {
    // clang-format off
    { "readline",                   &f_readline },
    { "add_history",                &f_add_history },
    { "rl_callback_handler_remove", &f_rl_callback_handler_remove },
    { NULL, NULL }
    // clang-format on
};
#endif

extern int exit_event, fullscreen_pending;
extern bool fast_forward;

void
monitor_init(void)
{
#if ENABLE_READLINE
    libedit_handle = dynld_module(LIBEDIT_LIBRARY, libedit_imports);

    if (!libedit_handle) {
        f_readline                   = NULL;
        f_add_history                = NULL;
        f_rl_callback_handler_remove = NULL;

        fprintf(stderr, "sdl_monitor: couldn't load " LIBEDIT_LIBRARY ", line editing will be limited.\n");
    }
#endif
}

void
monitor_close(void)
{
#if ENABLE_READLINE
    if (f_rl_callback_handler_remove)
        f_rl_callback_handler_remove();
#endif
}

static bool
monitor_process_media_command(uint8_t *id, char *fn, uint8_t *wp, char **xargv, int cmdargc)
{
    bool err = false;

    *id = atoi(xargv[1]);

    if (xargv[2][0] == '\'' || xargv[2][0] == '"') {
        for (int curarg = 2; curarg < cmdargc; curarg++) {
            if (strlen(fn) + strlen(xargv[curarg]) >= PATH_MAX) {
                err = true;
                fprintf(stderr, "Path name too long.\n");
            }

            strcat(fn, xargv[curarg] + (xargv[curarg][0] == '\'' || xargv[curarg][0] == '"'));

            if (fn[strlen(fn) - 1] == '\'' || fn[strlen(fn) - 1] == '"') {
                if (curarg + 1 < cmdargc && wp)
                    *wp = atoi(xargv[curarg + 1]);
                break;
            }

            strcat(fn, " ");
        }
    } else {
        if (strlen(xargv[2]) < PATH_MAX) {
            strcpy(fn, xargv[2]);
            if (wp) *wp = atoi(xargv[3]);
        } else {
            fprintf(stderr, "Path name too long.\n");
            err = true;
        }
    }

    if (fn[strlen(fn) - 1] == '\'' || fn[strlen(fn) - 1] == '"')
        fn[strlen(fn) - 1] = '\0';

    return err;
}

// From musl.
static char *
local_strsep(char **str, const char *sep)
{
    char *s = *str;
    char *end;

    if (!s)
        return NULL;
    end = s + strcspn(s, sep);
    if (*end)
        *end++ = 0;
    else
        end = 0;
    *str = end;

    return s;
}

void
monitor_execute_line(char *line)
{
    if (line) {
        char *xargv[512];
        int   cmdargc = 0;
        char *linecpy, *linespn;

        linecpy = linespn                 = strdup(line);
        linecpy[strcspn(linecpy, "\r\n")] = 0;

        if (!linecpy) {
            return;
        }

#if ENABLE_READLINE
        if (f_add_history)
            f_add_history(linecpy);
#endif

        memset(xargv, 0, sizeof(xargv));
        while (1) {
            xargv[cmdargc++] = local_strsep(&linespn, " ");
            if (xargv[cmdargc - 1] == NULL || cmdargc >= 512)
                break;
        }
        cmdargc--;
        if (strncasecmp(xargv[0], "help", 4) == 0) {
            printf(
                "fddload <id> <filename> <wp> - Load floppy disk image into drive <id>.\n"
                "cdload <id> <filename> - Load CD-ROM image into drive <id>.\n"
                "rdiskload <id> <filename> <wp> - Load removable disk image into removable disk drive <id>.\n"
                "cartload <id> <filename> <wp> - Load cartridge image into cartridge drive <id>.\n"
                "moload <id> <filename> <wp> - Load MO image into MO drive <id>.\n\n"
                "tapeload <id> <filename> <wp> - Load tape image into tape drive <id>.\n\n"
                "fddeject <id> - eject disk from floppy drive <id>.\n"
                "cdeject <id> - eject disc from CD-ROM drive <id>.\n"
                "rdiskeject <id> - eject removable disk image from removable disk drive <id>.\n"
                "carteject <id> - eject cartridge from drive <id>.\n"
                "moeject <id> - eject image from MO drive <id>.\n\n"
                "tapeeject <id> - eject image from tape drive <id>.\n\n"
                "hardreset - hard reset the emulated system.\n"
                "pause - pause the the emulated system.\n"
                "fastfwd - toggle fast forward.\n"
                "screenshot - save a screenshot.\n"
                "fullscreen - toggle fullscreen.\n"
                "version - print version and license information.\n"
                "exit - exit " EMU_NAME ".\n");
        } else if (strncasecmp(xargv[0], "exit", 4) == 0) {
            exit_event = 1;
        } else if (strncasecmp(xargv[0], "version", 7) == 0) {
#ifndef EMU_GIT_HASH
#    define EMU_GIT_HASH "0000000"
#endif

#if defined(__aarch64__) || defined(_M_ARM64)
#    define ARCH_STR "arm64"
#elif defined(__x86_64) || defined(__x86_64__) || defined(__amd64) || defined(_M_X64)
#    define ARCH_STR "x86_64"
#else
#    define ARCH_STR "unknown arch"
#endif

#ifdef USE_DYNAREC
#    ifdef USE_NEW_DYNAREC
#        define DYNAREC_STR "new dynarec"
#    else
#        define DYNAREC_STR "old dynarec"
#    endif
#else
#    define DYNAREC_STR "no dynarec"
#endif

            printf(
                "%s v%s [%s] [%s, %s]\n\n"
                "An emulator of old computers\n"
                "Authors: Miran Grča (OBattler), RichardG867, Jasmine Iwanek, TC1995, coldbrewed, Teemu Korhonen (Manaatti), "
                "Joakim L. Gilje, Adrien Moulin (elyosh), Daniel Balsom (gloriouscow), Cacodemon345, Fred N. van Kempen (waltje), "
                "Tiseno100, reenigne, and others.\n"
                "With previous core contributions from Sarah Walker, leilei, JohnElliott, greatpsycho, and others.\n\n"
                "Released under the GNU General Public License version 2 or later. See LICENSE for more information.\n",
                EMU_NAME, EMU_VERSION_FULL, EMU_GIT_HASH, ARCH_STR, DYNAREC_STR);
        } else if (strncasecmp(xargv[0], "fullscreen", 10) == 0) {
            video_fullscreen   = video_fullscreen ? 0 : 1;
            fullscreen_pending = 1;
        } else if (strncasecmp(xargv[0], "screenshot", 10) == 0) {
            startblit();
            ++monitors[0].mon_screenshots_raw;
            endblit();
            device_force_redraw();
        } else if (strncasecmp(xargv[0], "vramdump", 8) == 0 && cmdargc >= 2) {
            /* OS-Adapter oracle: dump primary SVGA VRAM to a raw file for
             * before/after byte-diff against our emulator (docs/INVESTIGATION-
             * cirrus-drag-tear.md).  Impl lives in vid_svga.c (svga_t defined). */
            extern void svga_dump_vram(const char *fn);
            svga_dump_vram(xargv[1]);
        } else if (strncasecmp(xargv[0], "geomdump", 8) == 0 && cmdargc >= 2) {
            /* OS-Adapter oracle: dump the DERIVED scan-out geometry (rowoffset,
             * hdisp, bpp) beside the registers it came from — the A/B channel
             * for "same VRAM bytes, different picture". */
            extern void svga_dump_geom(const char *fn);
            svga_dump_geom(xargv[1]);
        } else if (strncasecmp(xargv[0], "snapsave", 8) == 0 && cmdargc >= 2) {
            /* OS-Adapter 호환 스냅샷 (SNP2).  ★여기서 바로 뜨지 않는다 —
             * 모니터는 별도 스레드라 명령 중간의 CPU 상태를 잡는다.  요청만
             * 걸고 메인 스레드가 pc_run() 세이프포인트에서 수행한다. */
            osa_snap_request_save(xargv[1]);
            printf("Snapshot save queued: %s\n", xargv[1]);
        } else if (strncasecmp(xargv[0], "snapload", 8) == 0 && cmdargc >= 2) {
            osa_snap_request_load(xargv[1]);
            printf("Snapshot load queued: %s\n", xargv[1]);
        } else if (strncasecmp(xargv[0], "snapcheck", 9) == 0) {
            /* 왕복 게이트: save A -> load A -> save B -> 바이트 비교.
             * 새 장치 모듈이 «저장 안 되는 상태» 를 남겼는지 잡는다. */
            osa_snap_request_selfcheck(cmdargc >= 2 ? xargv[1] : NULL);
            printf("Snapshot self-check queued.\n");
        } else if (strncasecmp(xargv[0], "snapreplay", 10) == 0) {
            /* 재생 게이트: snapreplay [frames] [dir] */
            int n = (cmdargc >= 2) ? atoi(xargv[1]) : 0;
            osa_snap_request_replay_q(cmdargc >= 3 ? xargv[2] : NULL, n);
            printf("Snapshot replay gate queued (%d frames).\n", n ? n : 1000);
        } else if (strncasecmp(xargv[0], "blkarm", 6) == 0) {
            /* OS-Adapter blkring: start a fill-once block-start trace. */
            extern void osa_blkring_arm(void);
            osa_blkring_arm();
        } else if (strncasecmp(xargv[0], "blkdump", 7) == 0 && cmdargc >= 2) {
            /* OS-Adapter blkring: dump captured block-start trace to a file. */
            extern void osa_blkring_dump(const char *fn);
            osa_blkring_dump(xargv[1]);
        } else if (strncasecmp(xargv[0], "mmove", 5) == 0 && cmdargc >= 3) {
            /* OS-Adapter oracle: inject RELATIVE mouse motion straight into the
             * emulated mouse, the mirror of our `prun mmove`.  Headless runs on
             * a bare Xvfb with no window manager, so 86Box's SDL layer never
             * gets a capture click and xdotool motion is dropped before it ever
             * reaches mouse_scale() — the aux path then looks dead on this axis
             * for a reason that has nothing to do with the guest.  Going
             * straight at mouse_scale() removes the host window from the
             * comparison entirely (docs/device/DESIGN-GUEST-TIMER.md §열린 회귀). */
            /* ★캡처 게이트를 연다.  mouse_ps2.c:335 의 폴 조건이
             *   (mouse_capture || video_fullscreen) && mouse_scan && ...
             * 이라, 캡처가 없으면 델타를 받아도 **패킷을 만들지 않는다**.
             * 헤드리스 Xvfb 에는 WM 도 캡처 클릭도 없으니 영원히 0 이고, 그러면
             * 이 명령은 mouse_scale 까지만 닿고 게스트에는 아무것도 안 간다 —
             * 「주입은 됐는데 커서가 안 움직인다」로 보이고, 그게 교차 로드
             * 결함과 구별되지 않았다 (실측 2026-08-17, Win95·Tyrian 양쪽). */
            mouse_capture = 1;
            mouse_scale(atoi(xargv[1]), atoi(xargv[2]));
            /* ★fflush — 헤드리스에서 stdout 은 파일로 리다이렉트되어 완전버퍼다.
             * 이게 없으면 모니터의 응답이 로그에 안 나타나고, 그 침묵이
             * 「명령이 안 닿았다」와 구별되지 않는다 (실측: `version` 조차
             * 안 보였다).  진단 명령의 응답은 즉시 흘려야 증거가 된다. */
            printf("Mouse move: %s %s  (type=%d input_mode=%d moved=%d)\n",
                   xargv[1], xargv[2], mouse_type, mouse_input_mode, mouse_moved());
            fflush(stdout);
        } else if (strncasecmp(xargv[0], "mbutton", 7) == 0 && cmdargc >= 2) {
            /* Button bitmap (bit0 = left).  `mbutton 1` then `mbutton 0` is a
             * click; the guest sees it through the same packet path as motion. */
            mouse_set_buttons_ex(atoi(xargv[1]));
            printf("Mouse buttons: %s\n", xargv[1]);
            fflush(stdout);
        } else if (strncasecmp(xargv[0], "pause", 5) == 0) {
            plat_pause(dopause ^ 1);
            printf("%s", dopause ? "Paused.\n" : "Unpaused.\n");
        } else if (strncasecmp(xargv[0], "fastfwd", 7) == 0) {
            fast_forward ^= 1;
            printf("%s", fast_forward ? "Fast forward on.\n" : "Fast forward off.\n");
        } else if (strncasecmp(xargv[0], "hardreset", 9) == 0) {
            pc_reset_hard();
        } else if (strncasecmp(xargv[0], "cdload", 6) == 0 && cmdargc >= 3) {
            uint8_t id;
            bool    err = false;
            char    fn[PATH_MAX];

            if (!xargv[2] || !xargv[1]) {
                free(linecpy);
                return;
            }
            err =  monitor_process_media_command(&id, fn, NULL, xargv, cmdargc);
            if (!err) {

                if (fn[strlen(fn) - 1] == '\''
                    || fn[strlen(fn) - 1] == '"')
                    fn[strlen(fn) - 1] = '\0';
                printf("Inserting disc into CD-ROM drive %hhu: %s\n", id, fn);
                cdrom_mount(id, fn);
            }
        } else if (strncasecmp(xargv[0], "fddeject", 8) == 0 && cmdargc >= 2) {
            floppy_eject(atoi(xargv[1]));
        } else if (strncasecmp(xargv[0], "cdeject", 7) == 0 && cmdargc >= 2) {
            cdrom_eject(atoi(xargv[1]));
        } else if (strncasecmp(xargv[0], "moeject", 7) == 0 && cmdargc >= 2) {
            mo_eject(atoi(xargv[1]));
        } else if (strncasecmp(xargv[0], "carteject", 9) == 0 && cmdargc >= 2) {
            cartridge_eject(atoi(xargv[1]));
        } else if (strncasecmp(xargv[0], "rdiskeject", 10) == 0 && cmdargc >= 2) {
            rdisk_eject(atoi(xargv[1]));
        } else if (strncasecmp(xargv[0], "tapeeject", 9) == 0 && cmdargc >= 2) {
            tape_eject(atoi(xargv[1]));
        } else if (strncasecmp(xargv[0], "fddload", 7) == 0 && cmdargc >= 4) {
            uint8_t id;
            uint8_t wp;
            bool    err = false;
            char    fn[PATH_MAX];

            memset(fn, 0, sizeof(fn));

            if (!xargv[2] || !xargv[1]) {
                free(linecpy);
                return;
            }
            err = monitor_process_media_command(&id, fn, &wp, xargv, cmdargc);
            if (!err) {
                if (fn[strlen(fn) - 1] == '\''
                    || fn[strlen(fn) - 1] == '"')
                    fn[strlen(fn) - 1] = '\0';
                printf("Inserting disk into floppy drive %c: %s\n", id + 'A', fn);
                floppy_mount(id, fn, wp);
            }
        } else if (strncasecmp(xargv[0], "moload", 6) == 0 && cmdargc >= 4) {
            uint8_t id;
            uint8_t wp;
            bool    err = false;
            char    fn[PATH_MAX];

            memset(fn, 0, sizeof(fn));

            if (!xargv[2] || !xargv[1]) {
                free(linecpy);
                return;
            }
            err = monitor_process_media_command(&id, fn, &wp, xargv, cmdargc);
            if (!err) {
                if (fn[strlen(fn) - 1] == '\''
                    || fn[strlen(fn) - 1] == '"')
                    fn[strlen(fn) - 1] = '\0';
                printf("Inserting into mo drive %hhu: %s\n", id, fn);
                mo_mount(id, fn, wp);
            }
        } else if (strncasecmp(xargv[0], "cartload", 8) == 0 && cmdargc >= 4) {
            uint8_t id;
            uint8_t wp;
            bool    err = false;
            char    fn[PATH_MAX];

            memset(fn, 0, sizeof(fn));

            if (!xargv[2] || !xargv[1]) {
                free(linecpy);
                return;
            }
            err = monitor_process_media_command(&id, fn, &wp, xargv, cmdargc);
            if (!err) {
                if (fn[strlen(fn) - 1] == '\''
                    || fn[strlen(fn) - 1] == '"')
                    fn[strlen(fn) - 1] = '\0';
                printf("Inserting tape into cartridge holder %hhu: %s\n", id, fn);
                cartridge_mount(id, fn, wp);
            }
        } else if (strncasecmp(xargv[0], "rdiskload", 9) == 0 && cmdargc >= 4) {
            uint8_t id;
            uint8_t wp;
            bool    err = false;
            char    fn[PATH_MAX];

            memset(fn, 0, sizeof(fn));

            if (!xargv[2] || !xargv[1]) {
                free(linecpy);
                return;
            }
            err = monitor_process_media_command(&id, fn, &wp, xargv, cmdargc);
            if (!err) {
                if (fn[strlen(fn) - 1] == '\''
                    || fn[strlen(fn) - 1] == '"')
                    fn[strlen(fn) - 1] = '\0';
                printf("Inserting disk into removable disk drive %c: %s\n", id + 'A', fn);
                rdisk_mount(id, fn, wp);
            }
        } else if (strncasecmp(xargv[0], "tapeload", 8) == 0 && cmdargc >= 4) {
            uint8_t id;
            uint8_t wp;
            bool    err = false;
            char    fn[PATH_MAX];

            memset(fn, 0, sizeof(fn));

            if (!xargv[2] || !xargv[1]) {
                free(linecpy);
                return;
            }
            err = monitor_process_media_command(&id, fn, &wp, xargv, cmdargc);
            if (!err) {
                if (fn[strlen(fn) - 1] == '\''
                    || fn[strlen(fn) - 1] == '"')
                    fn[strlen(fn) - 1] = '\0';
                printf("Inserting disk into tape drive %c: %s\n", id + 'A', fn);
                tape_mount(id, fn, wp);
            }
        }
        free(linecpy);
    }
}

void
monitor_thread(UNUSED(void *param))
{
#if !defined(USE_CLI)
    /* OS-Adapter: the upstream gate was `isatty(stdin) && isatty(stdout)`, which
     * disables the monitor console under headless piping.  tools/86run.sh drives
     * the console over a FIFO (non-tty stdin) for scripted capture (vramdump /
     * screenshot), so run the loop whenever stdin exists — readline + prompt
     * only in the true interactive (tty) case, plain fgets otherwise. */
    int mon_tty = isatty(fileno(stdin)) && isatty(fileno(stdout));
    {
        char  *line = NULL;

        /* OS-Adapter: a non-tty stdin (86run.sh's FIFO) is fully buffered by
         * default, so fgets() blocks until ~4KB or EOF and a single-line command
         * never arrives.  Unbuffer it so each line is delivered immediately. */
        if (!mon_tty)
            setvbuf(stdin, NULL, _IONBF, 0);

        if (mon_tty)
            printf(EMU_NAME " monitor console.\n");
        while (!exit_event) {
            if (feof(stdin))
                break;

#    ifdef ENABLE_READLINE
            if (mon_tty && f_readline) {
                line = f_readline("(" EMU_NAME ") ");
                monitor_execute_line(line);
                free(line);
            } else {
#    endif
                char tmp[1024] = { 0 };

                if (mon_tty)
                    printf("(" EMU_NAME ") ");
                line = fgets(tmp, sizeof(tmp), stdin);

                monitor_execute_line(line);
#    ifdef ENABLE_READLINE
            }
#    endif
            line = NULL;
        }
    }
#endif
}
