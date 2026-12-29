/*
 * manager_create.c — New Machine's work on the install folder (manager_create.h).
 */

#define _GNU_SOURCE   /* copy_file_range · SEEK_DATA / SEEK_HOLE (§copy-disk) */
#include "ui/manager_create.h"
#include "ui/freedos_disk.h"
#include "host/selfupdate.h"
#include "config/devcfg.h"
#include "config/machine_order.h"   /* §mach-order */
#include "fs/meta.h"
#include "tools/host_disk.h"
#include "tools/serial.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#define PATH_CAP 1024
#define MAKING   ".making"     /* <pool>/.<name>.making — an image not finished yet */

static void say(char *err, UINTN cap, const char *fmt, const char *a)
{
    if (err && cap) snprintf(err, cap, fmt, a ? a : "");
}

/* ---- names ---------------------------------------------------------------- */

BOOLEAN mgr_name_ok(const char *install, const char *name, char *why, UINTN cap)
{
    return mgr_name_ok_except(install, name, NULL, why, cap);
}

BOOLEAN mgr_name_ok_except(const char *install, const char *name, const char *except, char *why, UINTN cap)
{
    size_t n = name ? strlen(name) : 0;
    if (n == 0)            { say(why, cap, "Type a name for the machine.", NULL); return FALSE; }
    if (n > MGR_NAME_MAX)  { say(why, cap, "The name is too long.", NULL); return FALSE; }
    if (name[0] == ' ' || name[n - 1] == ' ' || name[0] == '.' || name[n - 1] == '.') {
        say(why, cap, "A name cannot start or end with a space or a dot.", NULL); return FALSE;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || c > 0x7E || strchr("/\\:*?\"<>|$`", c)) {
            say(why, cap, "A name cannot contain  / \\ : * ? \" < > | $ `", NULL); return FALSE;
        }
    }
    if (!strcasecmp(name, "OS Adapter Manager")) {   /* the boot menu shows machines by their name (§grub-name) */
        say(why, cap, "\"%s\" is the Manager's own name in the boot menu.", name); return FALSE;
    }
    char p[PATH_CAP];
    snprintf(p, sizeof p, "%s/machines", install);
    DIR *d = opendir(p);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)))
            if (!strcasecmp(e->d_name, name) && !(except && !strcmp(e->d_name, except))) {   /* NTFS / exFAT compare without case */
                closedir(d);
                say(why, cap, "There is already a machine called \"%s\".", e->d_name);
                return FALSE;
            }
        closedir(d);
    }
    return TRUE;
}

/* ---- FreeDOS (ui/freedos_disk.c) --------------------------------------------- */

static BOOLEAN freedos_path(const char *file, char *out, UINTN cap)
{
    const char *root = meta_asset_root();
    if (!root) return FALSE;
    snprintf(out, cap, "%s/FREEDOS/%s", root, file);
    return access(out, R_OK) == 0;
}

UINT64 mgr_freedos_bytes(void)
{
    char p[PATH_CAP];
    return freedos_path("FDOS14.OSAD", p, sizeof p) ? freedos_disk_min(p) : 0;
}

/* The BLASTER line a Creative installer would write for the card in d. */
static void blaster_line(const dev_slots_t *d, char *out, UINTN cap)
{
    devcfg_sb_view_t v;
    devcfg_sb_view(d, &v);
    if (!v.present) { snprintf(out, cap, "REM set BLASTER= (no Sound Blaster in this machine)"); return; }
    BOOLEAN pro = v.model == 1, awe = v.model >= 2;
    UINT8 irq = v.irq ? v.irq : (pro ? 7 : 5);         /* `auto` = the card's power-on line */
    int n = snprintf(out, cap, "set BLASTER=A%X I%u D%u", v.base, irq, v.dma8);
    if (!pro && v.dma16 && v.dma16 < 8) n += snprintf(out + n, cap - n, " H%u", v.dma16);
    if (!pro && v.mpu401)              n += snprintf(out + n, cap - n, " P%X", v.mpu401_base);
    if (awe)                           n += snprintf(out + n, cap - n, " E%X", v.emu_base);
    snprintf(out + n, cap - n, " T%u", pro ? 4 : 6);
}

/* ---- files ------------------------------------------------------------------ */

/* On the disk before we say it is made: the page cache holds a small file for up to half a minute, and a power cut
 * in that time leaves it there with 0 bytes (2026-12-17: a new machine came up as the default one, without its C:). */
static BOOLEAN file_sync(FILE *f) { return fflush(f) == 0 && fsync(fileno(f)) == 0; }

static BOOLEAN write_file(const char *path, const char *txt, size_t n)
{
    FILE *f = fopen(path, "wb");
    if (!f) return FALSE;
    BOOLEAN ok = fwrite(txt, 1, n, f) == n;
    ok = ok && file_sync(f);
    return (fclose(f) == 0) && ok;
}

/* ---- §mach-order (config/machine_order.h) ------------------------------------ */

void mgr_order_load(const char *install, char *out, UINTN cap)
{
    char p[PATH_CAP + 32];
    snprintf(p, sizeof p, "%s/" MACHINE_ORDER_FILE, install);
    FILE *f = fopen(p, "rb");
    size_t n = f ? fread(out, 1, cap - 1, f) : 0;
    if (f) fclose(f);
    out[n] = 0;
}

static BOOLEAN order_write(const char *install, const char *txt, size_t n)
{
    char p[PATH_CAP + 32], t[PATH_CAP + 40];
    snprintf(p, sizeof p, "%s/manager", install);
    mkdir(p, 0755);
    snprintf(p, sizeof p, "%s/" MACHINE_ORDER_FILE, install);
    snprintf(t, sizeof t, "%s.new", p);
    if (write_file(t, txt, n) && rename(t, p) == 0) return TRUE;
    remove(t);
    serial_printf("[manager] ★cannot write %s\n", p);
    return FALSE;
}

/* The machine `from` is now `to`: from NULL = a new one (last), to NULL = removed.  No order file = by name, nothing to keep. */
static void order_replace(const char *install, const char *from, const char *to)
{
    char *in = malloc(MGR_ORDER_CAP), *out = malloc(MGR_ORDER_CAP + 300);
    if (in && out) {
        size_t o = 0;
        mgr_order_load(install, in, MGR_ORDER_CAP);
        for (const char *l = in; l && *l; ) {
            size_t n = strcspn(l, "\r\n");
            const char *w = l;
            if (from && n == strlen(from) && !memcmp(l, from, n)) { w = to; n = to ? strlen(to) : 0; }
            else if (to && n == strlen(to) && !memcmp(l, to, n)) n = 0;   /* a stale line of that name */
            if (n && o + n + 1 < MGR_ORDER_CAP) { memcpy(out + o, w, n); o += n; out[o++] = '\n'; }
            l = strchr(l, '\n');
            if (l) l++;
        }
        if (in[0]) {
            if (!from && to && o + strlen(to) + 1 < MGR_ORDER_CAP) o += (size_t)sprintf(out + o, "%s\n", to);
            order_write(install, out, o);
        }
    }
    free(in); free(out);
}

EFI_STATUS mgr_order_save(const char *install, const char *const *names, UINTN n)
{
    char *txt = malloc(MGR_ORDER_CAP);
    if (!txt) return EFI_OUT_OF_RESOURCES;
    size_t o = 0;
    for (UINTN i = 0; i < n; i++)
        if (o + strlen(names[i]) + 2 < MGR_ORDER_CAP) o += (size_t)sprintf(txt + o, "%s\n", names[i]);
    BOOLEAN ok = order_write(install, txt, o);
    free(txt);
    if (!ok) return EFI_ACCESS_DENIED;
    EFI_STATUS st = mgr_write_machines_cfg(install);
    return st == EFI_NOT_FOUND ? EFI_SUCCESS : st;          /* no GRUB here (a dev-box folder) */
}

static void guid_text(const UINT8 g[16], char *out, UINTN cap)
{
    snprintf(out, cap, "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
             g[3], g[2], g[1], g[0], g[5], g[4], g[7], g[6], g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
}

BOOLEAN mgr_machine_hidden(const char *install, const char *name);

static void rm_tree(const char *p)
{
    DIR *d = opendir(p);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char q[PATH_CAP];
            snprintf(q, sizeof q, "%s/%s", p, e->d_name);
            struct stat st;
            if (!lstat(q, &st) && S_ISDIR(st.st_mode)) rm_tree(q); else unlink(q);
        }
        closedir(d);
    }
    rmdir(p);
}

static BOOLEAN machine_ini_write(const char *path, const char *id, BOOLEAN hidden);
static void    new_machine_id(char *out, UINTN cap);

void mgr_size_text(UINT64 mb, char *out, UINTN cap)
{
    if (mb >= 1024 && mb % 1024 == 0) snprintf(out, cap, "%llu GB", (unsigned long long)(mb / 1024));
    else if (mb >= 1024)              snprintf(out, cap, "%.1f GB", (double)mb / 1024.0);
    else                              snprintf(out, cap, "%llu MB", (unsigned long long)mb);
}

BOOLEAN mgr_parse_size(const char *txt, UINT32 *mb, char *why, UINTN cap)
{
    const char *p = txt;
    while (*p == ' ') p++;
    char *end;
    double v = strtod(p, &end);
    if (end == p || v <= 0) { say(why, cap, "Type a size, such as 80 GB or 340 MB.%s", ""); return FALSE; }
    while (*end == ' ') end++;
    double unit = 0;
    if      ((end[0] | 0x20) == 'g') unit = 1024;
    else if ((end[0] | 0x20) == 'm') unit = 1;
    else if ((end[0] | 0x20) == 't') unit = 1024 * 1024;
    if (!unit) { say(why, cap, "Add MB or GB to the number (80 GB, 340 MB).%s", ""); return FALSE; }
    end++;
    if ((end[0] | 0x20) == 'b') end++;
    while (*end == ' ') end++;
    if (*end) { say(why, cap, "Type a size, such as 80 GB or 340 MB.%s", ""); return FALSE; }
    double m = v * unit;
    if (m < MGR_DISK_MIN_MB) { say(why, cap, "A disk image is at least 16 MB.%s", ""); return FALSE; }
    if (m > MGR_DISK_MAX_MB) { say(why, cap, "A disk image is at most 2 TB (an MBR disk).%s", ""); return FALSE; }
    *mb = (UINT32)(m + 0.5);
    return TRUE;
}

/* ---- §image-fill — making a disk image ------------------------------------------ */

/* A machine or an image being made, on a worker (§create-busy); done · total = the zeros (below). */
static struct {
    pthread_t  th;
    int        state;           /* 0 none · 1 running · 2 finished (atomic) */
    int        cancel;          /* atomic */
    UINT64     total, done;     /* bytes (atomic) */
    UINT64     t0;              /* when the filling began (ms) */
    BOOLEAN    machine;         /* mgr_create · else one image (dir · name · bytes) */
    char       install[PATH_CAP], dir[PATH_CAP], name[256], err[160];
    UINT64     bytes;
    mgr_new_t  n;
    EFI_STATUS st;
} g_mk;

static UINT64 now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (UINT64)t.tv_sec * 1000 + (UINT64)t.tv_nsec / 1000000; }

/* Zeros over the whole file.  exFAT · NTFS · FAT know no holes: they note how far a file was written and, at the first
 * write beyond, fill everything up to it — a guest touching the end of a fresh 200 GB disk would hang for as long as
 * 200 GB take (2026-12-17: 4 KB at the end of an 8 GB image = 8 GB written).  So it is done here, where it can be seen.
 * Each piece is waited for: the count is what is on the disk, not in memory. */
static BOOLEAN image_fill(int fd, UINT64 bytes)
{
    enum { PIECE = 8 << 20 };
    void *z = calloc(1, PIECE);
    if (!z) { errno = ENOMEM; return FALSE; }
    __atomic_store_n(&g_mk.done, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_mk.t0, now_ms(), __ATOMIC_RELAXED);
    __atomic_store_n(&g_mk.total, bytes, __ATOMIC_RELEASE);
    BOOLEAN ok = TRUE;
    UINT64 at = 0;
    while (ok && at < bytes) {
        if (__atomic_load_n(&g_mk.cancel, __ATOMIC_ACQUIRE)) { errno = ECANCELED; ok = FALSE; break; }
        size_t k = bytes - at < PIECE ? (size_t)(bytes - at) : (size_t)PIECE;
        ssize_t w = pwrite(fd, z, k, (off_t)at);
        if (w <= 0) { if (!w) errno = ENOSPC; ok = FALSE; break; }
#ifdef __linux__
        /* this piece starts on its way; the one before it is waited for */
        if (sync_file_range(fd, (off_t)at, w, SYNC_FILE_RANGE_WRITE)
            || (at >= PIECE && sync_file_range(fd, (off_t)(at - PIECE), PIECE,
                    SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE | SYNC_FILE_RANGE_WAIT_AFTER))) { ok = FALSE; break; }
#else
        if ((at / PIECE) % 8 == 7 && fdatasync(fd)) { ok = FALSE; break; }
#endif
        at += (UINT64)w;
        __atomic_store_n(&g_mk.done, at, __ATOMIC_RELAXED);
    }
    int e = errno;
    __atomic_store_n(&g_mk.total, 0, __ATOMIC_RELEASE);
    free(z);
    errno = e;
    return ok;
}

/* <dir>/<name>, an empty disk of `bytes` — or FreeDOS's, when blaster (its sound line) is given.  Made under a name of
 * its own and renamed when it is all on the disk: a power cut leaves no half-made image that looks whole. */
static BOOLEAN image_make(const char *dir, const char *name, UINT64 bytes, const char *blaster, char *err, UINTN cap)
{
    char path[PATH_CAP + 300], tmp[PATH_CAP + 320];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    snprintf(tmp, sizeof tmp, "%s/.%s" MAKING, dir, name);
    if (!access(path, F_OK)) { say(err, cap, "%s is already there - pick another name.", name); return FALSE; }
    int fd = open(tmp, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { say(err, cap, "Cannot make the disk image (%s).", strerror(errno)); return FALSE; }
    BOOLEAN holes, ok, fat = FALSE;
    struct statfs f;
    (void)mgr_vol_free_mb(dir, &holes);
    if (!statfs(dir, &f)) fat = (unsigned long)f.f_type == 0x4d44UL;     /* FAT: ftruncate itself would do the filling */
    BOOLEAN grow = fat;                                                  /* the filling makes the size */
#ifdef _WIN32
    /* Windows fills a file up to its size when it is closed: sized first, a cancelled (or closed) 8 GB image on an exFAT
     * USB still wrote all 8 GB, ~15 min with the Manager not answering (2026-12-19). */
    grow = grow || !holes;
#endif
    ok = (grow || !ftruncate(fd, (off_t)bytes)) && (holes || image_fill(fd, bytes));
    if (!ok) {
        if (errno == ECANCELED) say(err, cap, "Cancelled.  Nothing was made.%s", "");
        else                    say(err, cap, "Cannot make the disk image (%s).", strerror(errno));
    }
    if (ok && blaster) {
        char src[PATH_CAP], b32[PATH_CAP];
        const char *why = "The FreeDOS disk is not available.";
        ok = freedos_path("FDOS14.OSAD", src, sizeof src) && mgr_freedos_bytes() <= bytes;
        (void)freedos_path("BOOT32.BIN", b32, sizeof b32);
        ok = ok && freedos_disk_make(fd, bytes, src, b32, blaster, &why);
        if (!ok) say(err, cap, "%s", why);
    }
    if (fsync(fd) && ok) { say(err, cap, "Writing the disk image failed (%s).", strerror(errno)); ok = FALSE; }
    if (close(fd) && ok) { say(err, cap, "Writing the disk image failed (%s).", strerror(errno)); ok = FALSE; }
    if (ok && rename(tmp, path)) { say(err, cap, "Cannot make the disk image (%s).", strerror(errno)); ok = FALSE; }
    if (!ok) { unlink(tmp); return FALSE; }
    serial_printf("[disk] new image %s (%u MB%s%s%s)\n", path, (unsigned)(bytes >> 20), holes ? ", sparse" : ", filled",
                  blaster ? ", FreeDOS: " : "", blaster ? blaster : "");
    return TRUE;
}

/* What a power cut left of an image being made.  Only where no other program of ours can be making one (the appliance). */
void mgr_drop_half_images(const char *install)
{
    char dir[PATH_CAP], p[PATH_CAP + 300];
    snprintf(dir, sizeof dir, "%s/disks", install);
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        size_t n = strlen(e->d_name), m = strlen(MAKING);
        if (e->d_name[0] != '.' || n <= m || strcmp(e->d_name + n - m, MAKING)) continue;
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        serial_printf("[disk] %s: left half-made - removed\n", p);
        unlink(p);
    }
    closedir(d);
}

EFI_STATUS mgr_create(const char *install, const mgr_new_t *n, char *err, UINTN cap)
{
    char dir[PATH_CAP], p[PATH_CAP + 32];
    if (!mgr_name_ok(install, n->name, err, cap)) return EFI_INVALID_PARAMETER;
    snprintf(dir, sizeof dir, "%s/machines", install);
    mkdir(dir, 0755);
    snprintf(dir, sizeof dir, "%s/machines/%s", install, n->name);

    /* SETUP.INI: the class's board and CPU (devspec CLASSES) + the chosen cards. */
    const devspec_mclass_t *mc = &devspec_mclasses[n->mclass < DEVSPEC_CLASS_COUNT ? n->mclass : DEVSPEC_CLASS_DEFAULT];
    if (mc->board < 0) { say(err, cap, "That machine class is not available yet.%s", ""); return EFI_UNSUPPORTED; }
    const char *board = devspec_machines[mc->board].name;
    dev_slots_t d;
    devcfg_defaults(&d, board);
    INT32 vs = devcfg_slot_of_class(&d, DEVCLS_VIDEO, 0), ss = devcfg_slot_of_class(&d, DEVCLS_SOUND, 0);
    INT32 as = devcfg_slot_of_class(&d, DEVCLS_ADDON3D, 0), ns = devcfg_slot_of_class(&d, DEVCLS_NIC, 0);
    if (vs >= 0) devcfg_set_dev(&d, (UINTN)vs, n->video_dev);
    if (ss >= 0) devcfg_set_dev(&d, (UINTN)ss, n->sound_dev);
    if (as >= 0) devcfg_set_dev(&d, (UINTN)as, n->addon_dev);
    if (ns >= 0) devcfg_set_dev(&d, (UINTN)ns, n->nic_dev);
    static char ini[16384];
    int k = snprintf(ini, sizeof ini,
                     "; /SETUP.INI — written by OS Adapter Manager (New Machine)\n\n"
                     "[system]\nram_mb = %u\nmachine = %s\ncpu_model = %s\ncpu_mhz = 0\n"
                     /* §usb-ctl — a new machine has its board's USB on (an ini without
                      * the key is an older machine: off · setup_cfg.h). */
                     "\n[ports]\nusb_controller = on\n%s%s"
                     /* §mon-model — a monitor of the class's year (devspec CLASSES monitor) */
                     "\n[video]\nmonitor_edid = %s\n",
                     (unsigned)n->ram_mb, board, devspec_cpus[mc->cpu_model].name,
                     /* Host USB Device / (auto) on every port (2026-12-27 user) */
                     "usb_port1 = device\nusb_port2 = device\nusb_port3 = device\nusb_port4 = device\n"
                     "usb_port5 = device\nusb_port6 = device\nusb_port7 = device\nusb_port8 = device\n",
                     /* §nm-pv — Machine ▶ Board & BIOS ▶ VirtIO (written only when on, as Setup does) */
                     n->paravirt ? "virtio = on\n" : "", mc->monitor);
    UINTN len = devcfg_write_ini(&d, ini, sizeof ini, (UINTN)k);
    /* The C: image's name in the shared pool (<install>/disks — DESIGN-INSTALL-LAYOUT.md):
     * what the wizard took, else <name>-C.IMG.  Refused before anything is made when the
     * name is taken. */
    BOOLEAN ok = TRUE;
    char pool[PATH_CAP + 8], cname[256] = "";
    snprintf(pool, sizeof pool, "%s/disks", install);
    if (ok && n->disk == MGR_DISK_IMAGE) {
        char want[256];
        if (n->disk_name[0]) snprintf(want, sizeof want, "%s", n->disk_name);
        else mgr_default_disk_name(pool, n->name, 'C', want, sizeof want);
        if (!mgr_disk_name_ok(want, NULL, cname, sizeof cname, err, cap)) ok = FALSE;
        else {
            snprintf(p, sizeof p, "%s/%s", pool, cname);
            if (!access(p, F_OK)) { say(err, cap, "%s is already in the disk pool - pick another name.", cname); ok = FALSE; }
        }
    }

    /* The image first, the machine's folder after it: a machine in the list has its disk. */
    char img[PATH_CAP + 300] = "";
    if (ok && n->disk == MGR_DISK_IMAGE) {
        char line[96];
        blaster_line(&d, line, sizeof line);
        mkdir(pool, 0755);
        ok = image_make(pool, cname, (UINT64)n->disk_mb << 20, n->freedos ? line : NULL, err, cap);
        if (ok) snprintf(img, sizeof img, "%s/%s", pool, cname);
    }
    if (!ok) return EFI_DEVICE_ERROR;
    if (mkdir(dir, 0755)) {
        say(err, cap, "Cannot make the machine folder (%s).", strerror(errno));
        if (img[0]) unlink(img);
        return EFI_ACCESS_DENIED;
    }

    snprintf(p, sizeof p, "%s/SETUP.INI", dir);
    ok = ok && write_file(p, ini, len);
    /* *.DEFAULTS.INI = «as created» — what Setup's F9 (Load Defaults) goes back to, as the
     * harness writes the ini's own (make-machine-dir.sh).  Without it F9 fell to the code's
     * defaults: C: emptied, the wizard's RAM / cards replaced. */
    snprintf(p, sizeof p, "%s/SETUP.DEFAULTS.INI", dir);
    ok = ok && write_file(p, ini, len);

    /* MACHINE.INI — the machine's id (a new one). */
    if (ok) {
        char mid[64];
        snprintf(p, sizeof p, "%s/MACHINE.INI", dir);
        new_machine_id(mid, sizeof mid);
        ok = machine_ini_write(p, mid, FALSE);
        if (!ok) say(err, cap, "Cannot write MACHINE.INI.", NULL);
    }

    /* §class-clock (2026-12-27 user) — CMOS.DEFAULTS.INI: the clock starts in the class's year (cmos.c reads it on the
     * first start and on Load Setup Defaults).  Not a CMOS.BIN: a saved NVRAM makes the first boot's seeders stand down. */
    if (ok && n->clock_year) {
        char ck[256];
        const int c = snprintf(ck, sizeof ck,
                               "; /CMOS.DEFAULTS.INI - written by OS Adapter Manager (New Machine)\n"
                               "; the year the clock starts in; month, day and time are the current ones\n\n"
                               "[cmos]\nyear        = %u\nfirst_start = 1\n", (unsigned)n->clock_year);
        snprintf(p, sizeof p, "%s/CMOS.DEFAULTS.INI", dir);
        ok = write_file(p, ck, (size_t)c);
        if (!ok) say(err, cap, "Cannot write CMOS.DEFAULTS.INI.", NULL);
    }

    /* TOPOLOGY.INI: C: and the installation media — every other slot is topology.c's default. */
    const BOOLEAN media = n->media != MGR_MEDIA_NONE && n->media_ref[0];
    if (ok && (n->disk != MGR_DISK_NONE || media)) {
        char id[300] = "";
        snprintf(id, sizeof id, "image = %s", cname);
        if (n->disk == MGR_DISK_PASS) {
            host_disk_t *hd = host_disk_get((UINTN)n->pass_hd);
            if (!hd) { say(err, cap, "That disk is gone.", NULL); ok = FALSE; }
            else if (hd->is_gpt) { char g[40]; guid_text(hd->gpt_disk_guid, g, sizeof g); snprintf(id, sizeof id, "identity_gpt_disk = %s", g); }
            else snprintf(id, sizeof id, "identity_mbr = %08X\nidentity_volser = 00000000", hd->mbr_disk_signature);
        }
        if (ok) {
            int t = snprintf(ini, sizeof ini, "; /TOPOLOGY.INI — written by OS Adapter Manager (New Machine)\n\n");
            if (n->disk != MGR_DISK_NONE)
                t += snprintf(ini + t, sizeof ini - (size_t)t, "[hdd.0]\nide   = primary_master\n%s\n\n", id);
            /* §os-preset — the drives are the defaults' (CD = secondary master · A: = 1.44 MB): only the image */
            if (media && n->media == MGR_MEDIA_CD)
                t += snprintf(ini + t, sizeof ini - (size_t)t, "[cd.0]\nide   = secondary_master\nimage = %s\n", n->media_ref);
            if (media && n->media == MGR_MEDIA_FLOPPY)
                t += snprintf(ini + t, sizeof ini - (size_t)t, "[fdd.a]\nimage = %s\n", n->media_ref);
            snprintf(p, sizeof p, "%s/TOPOLOGY.INI", dir);
            ok = write_file(p, ini, (size_t)t);
            snprintf(p, sizeof p, "%s/TOPOLOGY.DEFAULTS.INI", dir);
            ok = ok && write_file(p, ini, (size_t)t);
        }
    } else if (!ok) say(err, cap, "Cannot write SETUP.INI.", NULL);

    /* BOOT.INI (§os-preset): from the installation media's drive first, then C: — as the installs it was
     * checked on (experiments/ini/win95/trio64/install-kor.ini · msdoskr/trio64/install.ini).  Without
     * media there is none: boot_cfg's default (C: only). */
    if (ok && media) {
        int t = snprintf(ini, sizeof ini, "; /BOOT.INI — written by OS Adapter Manager (New Machine)\n\n"
                                          "[boot]\npriority = %s\ntimeout  = 0\n",
                         n->media == MGR_MEDIA_CD ? "0xE0, 0x80" : "0x00, 0x80");
        snprintf(p, sizeof p, "%s/BOOT.INI", dir);
        ok = write_file(p, ini, (size_t)t);
        snprintf(p, sizeof p, "%s/BOOT.DEFAULTS.INI", dir);
        ok = ok && write_file(p, ini, (size_t)t);
        if (!ok) say(err, cap, "Cannot write BOOT.INI.", NULL);
    }

    if (!ok) { rm_tree(dir); if (img[0]) unlink(img); return EFI_DEVICE_ERROR; }
    serial_printf("[manager] machine '%s' created (ram %u MB, disk %s%s%s)\n", n->name, (unsigned)n->ram_mb,
                  n->disk == MGR_DISK_IMAGE ? "pool:" : n->disk == MGR_DISK_PASS ? "passthrough" : "none",
                  n->disk == MGR_DISK_IMAGE ? cname : "",
                  n->disk == MGR_DISK_IMAGE && n->freedos ? " + FreeDOS" : "");
    order_replace(install, NULL, n->name);
    mgr_write_machines_cfg(install);
    return EFI_SUCCESS;
}

/* ---- machines.cfg -------------------------------------------------------------- */

static char g_order[MGR_ORDER_CAP];                       /* §mach-order — for cmp_name */
static int cmp_name(const void *a, const void *b) { return machine_order_cmp(g_order, *(char *const *)a, *(char *const *)b); }

EFI_STATUS mgr_write_machines_cfg(const char *install)
{
    char path[PATH_CAP], tmp[PATH_CAP + 8];
    snprintf(path, sizeof path, "%s/boot/grub/machines.cfg", install);
    FILE *f = fopen(path, "rb");
    if (!f) return EFI_NOT_FOUND;                  /* a dev-box folder has no GRUB */
    static char old[65536];
    size_t n = fread(old, 1, sizeof old - 1, f);
    fclose(f);
    old[n] = 0;

    /* Header = everything before the first menuentry; the Manager's kernel + initrd
     * lines are the template every machine's entry is made from. */
    char *me = strstr(old, "\nmenuentry \"OS Adapter Manager\"");
    if (!me) { serial_printf("[manager] ★machines.cfg has no Manager entry — not rewritten\n"); return EFI_NOT_FOUND; }
    char *lx = strstr(me, "\n    linux "), *ir = lx ? strstr(lx + 1, "\n    initrd ") : NULL, *end = ir ? strstr(ir + 1, "\n}") : NULL;
    if (!lx || !ir || !end) return EFI_NOT_FOUND;
    char *first = strstr(old, "\nmenuentry ");
    size_t hdr_n = (size_t)(first - old) + 1;
    /* the Manager entry AND what follows it (§self-update: the «previous version» block) */
    size_t mgr_n = strlen(me + 1);
    char linux_line[2048], initrd_line[512];
    snprintf(linux_line, sizeof linux_line, "%.*s", (int)(ir - (lx + 1)), lx + 1);
    snprintf(initrd_line, sizeof initrd_line, "%.*s", (int)(end - (ir + 1)), ir + 1);

    char *names[256]; int nn = 0;
    char mdir[PATH_CAP];
    snprintf(mdir, sizeof mdir, "%s/machines", install);
    DIR *d = opendir(mdir);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) && nn < 256) {
            if (e->d_name[0] == '.') continue;
            char q[PATH_CAP + 256]; struct stat st;
            snprintf(q, sizeof q, "%s/%s", mdir, e->d_name);
            if (!stat(q, &st) && S_ISDIR(st.st_mode) && !mgr_machine_hidden(install, e->d_name))
                names[nn++] = strdup(e->d_name);
        }
        closedir(d);
    }
    mgr_order_load(install, g_order, sizeof g_order);
    qsort(names, (size_t)nn, sizeof names[0], cmp_name);

    snprintf(tmp, sizeof tmp, "%s.new", path);
    f = fopen(tmp, "wb");
    if (!f) { for (int i = 0; i < nn; i++) free(names[i]); return EFI_ACCESS_DENIED; }
    /* §grub-order (2026-11-19 user): machines in the Manager's list order, the Manager
     * LAST — no `set default`, so a GRUB of our own (boot USB) boots the first machine,
     * and a fresh install (no machines) boots the Manager. */
    fwrite(old, 1, hdr_n, f);
    for (int i = 0; i < nn; i++) {
        fprintf(f, "menuentry \"%s\" {\n%s \"osa.machine=%s\"\n%s\n}\n\n",
                names[i], linux_line, names[i], initrd_line);
        free(names[i]);
    }
    fwrite(me + 1, 1, mgr_n, f);
    if (mgr_n && me[mgr_n] != '\n') fputc('\n', f);
    BOOLEAN ok = file_sync(f);
    ok = (fclose(f) == 0) && ok;
    if (ok) {                                      /* the same menu: nothing to write (looked at whenever the Manager starts) */
        static char now[65536];
        f = fopen(tmp, "rb");
        size_t k = f ? fread(now, 1, sizeof now, f) : 0;
        if (f) fclose(f);
        if (f && k == n && !memcmp(now, old, n)) { remove(tmp); return EFI_SUCCESS; }
    }
    ok = ok && rename(tmp, path) == 0;
    if (ok) {                                      /* the rename itself, too — else a power cut brings the old menu back */
        int fd = open(path, O_RDWR | O_CLOEXEC);
        ok = fd >= 0 && fsync(fd) == 0;
        if (fd >= 0) close(fd);
    }
    serial_printf("[manager] %s rewritten: Manager + %d machine(s)%s\n", path, nn, ok ? "" : " ★FAILED");
    if (ok) su_boot_place_sync(install);
    return ok ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}

/* ---- the per-machine menu ----------------------------------------------------- */

static void machine_ini_path(const char *install, const char *name, char *out, UINTN cap)
{
    snprintf(out, cap, "%s/machines/%s/MACHINE.INI", install, name);
}

/* MACHINE.INI = [machine] id (DESIGN-INSTALL-LAYOUT.md §배치 — the machine's identity,
 * follows a rename, a clone gets a new one) + [manager] boot_menu.  Read whole, written
 * whole: both keys always go back. */
static void machine_ini_read(const char *path, char *id, UINTN idcap, BOOLEAN *hidden)
{
    char line[256];
    if (id && idcap) id[0] = 0;
    if (hidden) *hidden = FALSE;
    FILE *f = fopen(path, "rb");
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        char *k = line;
        while (*k == ' ' || *k == '\t') k++;
        char *v = strchr(k, '=');
        if (!v || *k == ';') continue;
        char *ve = v + 1;
        while (*ve == ' ' || *ve == '\t') ve++;
        char val[128];
        snprintf(val, sizeof val, "%s", ve);
        for (int i = (int)strlen(val) - 1; i >= 0 && (val[i] == '\n' || val[i] == '\r' || val[i] == ' '); i--) val[i] = 0;
        if (!strncasecmp(k, "boot_menu", 9) && hidden) *hidden = !strncasecmp(val, "hidden", 6);
        else if (!strncasecmp(k, "id", 2) && (k[2] == ' ' || k[2] == '\t' || k[2] == '=') && id) snprintf(id, idcap, "%s", val);
    }
    fclose(f);
}

static BOOLEAN machine_ini_write(const char *path, const char *id, BOOLEAN hidden)
{
    char txt[512];
    int n = snprintf(txt, sizeof txt,
                     "; /MACHINE.INI — this machine's identity and OS Adapter Manager's notes on it\n\n"
                     "[machine]\nid = %s\n\n[manager]\nboot_menu = %s\n", id, hidden ? "hidden" : "shown");
    return write_file(path, txt, (size_t)n);
}

static void new_machine_id(char *out, UINTN cap)
{
    UINT8 b[16] = { 0 };
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0 || read(fd, b, sizeof b) != (ssize_t)sizeof b) {
        UINT64 t = (UINT64)time(NULL) ^ ((UINT64)getpid() << 32);
        for (int i = 0; i < 16; i++) b[i] ^= (UINT8)(t >> ((i % 8) * 8)) ^ (UINT8)(i * 37);
    }
    if (fd >= 0) close(fd);
    b[6] = (UINT8)((b[6] & 0x0F) | 0x40);           /* UUID v4 */
    b[8] = (UINT8)((b[8] & 0x3F) | 0x80);
    snprintf(out, cap, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

BOOLEAN mgr_machine_id(const char *machine_dir, char *out, UINTN cap, BOOLEAN create)
{
    char p[PATH_CAP + 32];
    BOOLEAN hidden;
    snprintf(p, sizeof p, "%s/MACHINE.INI", machine_dir);
    machine_ini_read(p, out, cap, &hidden);
    if (out[0] || !create) return out[0] != 0;
    new_machine_id(out, cap);
    if (!machine_ini_write(p, out, hidden)) { out[0] = 0; return FALSE; }
    serial_printf("[machine] new id %s (%s)\n", out, p);
    return TRUE;
}

BOOLEAN mgr_machine_hidden(const char *install, const char *name)
{
    char p[PATH_CAP + 64];
    BOOLEAN hidden;
    machine_ini_path(install, name, p, sizeof p);
    machine_ini_read(p, NULL, 0, &hidden);
    return hidden;
}

EFI_STATUS mgr_set_hidden(const char *install, const char *name, BOOLEAN hidden)
{
    char p[PATH_CAP + 64], id[64];
    machine_ini_path(install, name, p, sizeof p);
    machine_ini_read(p, id, sizeof id, NULL);
    if (!id[0]) new_machine_id(id, sizeof id);
    if (!machine_ini_write(p, id, hidden)) return EFI_ACCESS_DENIED;
    serial_printf("[manager] '%s' %s the GRUB menu\n", name, hidden ? "hidden from" : "shown in");
    return mgr_write_machines_cfg(install) == EFI_ACCESS_DENIED ? EFI_ACCESS_DENIED : EFI_SUCCESS;
}

EFI_STATUS mgr_rename(const char *install, const char *from, const char *to, char *err, UINTN cap)
{
    if (!mgr_name_ok_except(install, to, from, err, cap)) return EFI_INVALID_PARAMETER;
    if (!strcmp(from, to)) return EFI_SUCCESS;
    char a[PATH_CAP + 64], b[PATH_CAP + 64];
    snprintf(a, sizeof a, "%s/machines/%s", install, from);
    snprintf(b, sizeof b, "%s/machines/%s", install, to);
    if (rename(a, b)) { say(err, cap, "Cannot rename the folder (%s).", strerror(errno)); return EFI_ACCESS_DENIED; }
    serial_printf("[manager] '%s' renamed to '%s'\n", from, to);
    order_replace(install, from, to);
    mgr_write_machines_cfg(install);
    return EFI_SUCCESS;
}

EFI_STATUS mgr_remove(const char *install, const char *name, char *err, UINTN cap)
{
    char a[PATH_CAP + 64];
    struct stat st;
    snprintf(a, sizeof a, "%s/machines/%s", install, name);
    if (!name[0] || stat(a, &st) || !S_ISDIR(st.st_mode)) { say(err, cap, "No machine called \"%s\".", name); return EFI_NOT_FOUND; }
    rm_tree(a);
    if (!stat(a, &st)) { say(err, cap, "Some files of \"%s\" could not be removed.", name); return EFI_ACCESS_DENIED; }
    serial_printf("[manager] '%s' removed\n", name);
    order_replace(install, name, NULL);
    mgr_write_machines_cfg(install);
    return EFI_SUCCESS;
}

/* ---- §clone — Manager ▶ Clone… (DESIGN-INSTALL-LAYOUT.md §클론) ----------------
 * The settings and the machine's state that is not a moment in time: every file of the
 * folder but
 *   SNAPSHOT/ · SCREENSHOT/   snapshots are tied to the original's disks at that moment
 *   MACHINE.INI               the clone is another machine: a new id (boot_menu kept)
 *   disks/ · HLOG*.TXT · .*   (no disks live in a machine folder · logs · harness marks)
 * Hard disks are SHARED — the slots name the same pool images (2026-11-19 user: no asking).
 * SETUP.INI's snapshot_dir / capture_dir are dropped: two machines in one snapshot folder
 * would overwrite each other's slots. */
static BOOLEAN clone_skip(const char *name, BOOLEAN top)
{
    if (name[0] == '.') return TRUE;
    if (!top) return FALSE;
    return !strcasecmp(name, "SNAPSHOT") || !strcasecmp(name, "SCREENSHOT") || !strcasecmp(name, "MACHINE.INI")
        || !strcasecmp(name, "disks") || !strncasecmp(name, "HLOG", 4);
}

static BOOLEAN copy_file(const char *src, const char *dst, BOOLEAN drop_dirs)
{
    static char buf[1 << 16];
    FILE *in = fopen(src, "rb");
    if (!in) return FALSE;
    FILE *out = fopen(dst, "wb");
    if (!out) { fclose(in); return FALSE; }
    BOOLEAN ok = TRUE;
    if (drop_dirs) {                                    /* SETUP*.INI — line by line */
        char line[1024];
        while (fgets(line, sizeof line, in)) {
            char *k = line;
            while (*k == ' ' || *k == '\t') k++;
            if (!strncasecmp(k, "snapshot_dir", 12) || !strncasecmp(k, "capture_dir", 11)) continue;
            if (fputs(line, out) < 0) ok = FALSE;
        }
    } else {
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, in)) > 0)
            if (fwrite(buf, 1, n, out) != n) { ok = FALSE; break; }
    }
    ok = !ferror(in) && ok;
    fclose(in);
    ok = ok && file_sync(out);
    return (fclose(out) == 0) && ok;
}

static BOOLEAN copy_tree(const char *src, const char *dst, BOOLEAN top)
{
    DIR *d = opendir(src);
    if (!d) return FALSE;
    BOOLEAN ok = TRUE;
    struct dirent *e;
    while (ok && (e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || clone_skip(e->d_name, top)) continue;
        char a[PATH_CAP + 300], b[PATH_CAP + 300];
        struct stat st;
        snprintf(a, sizeof a, "%s/%s", src, e->d_name);
        snprintf(b, sizeof b, "%s/%s", dst, e->d_name);
        if (lstat(a, &st)) continue;
        if (S_ISDIR(st.st_mode)) ok = (mkdir(b, 0755) == 0 || errno == EEXIST) && copy_tree(a, b, FALSE);
        else if (S_ISREG(st.st_mode))
            ok = copy_file(a, b, top && !strncasecmp(e->d_name, "SETUP", 5) && strcasestr(e->d_name, ".INI") != NULL);
    }
    closedir(d);
    return ok;
}

EFI_STATUS mgr_clone(const char *install, const char *from, const char *to, char *err, UINTN cap)
{
    if (!mgr_name_ok(install, to, err, cap)) return EFI_INVALID_PARAMETER;
    char a[PATH_CAP + 64], b[PATH_CAP + 64], p[PATH_CAP + 96], id[64];
    snprintf(a, sizeof a, "%s/machines/%s", install, from);
    snprintf(b, sizeof b, "%s/machines/%s", install, to);
    if (mkdir(b, 0755)) { say(err, cap, "Cannot make the machine folder (%s).", strerror(errno)); return EFI_ACCESS_DENIED; }
    BOOLEAN ok = copy_tree(a, b, TRUE);
    snprintf(p, sizeof p, "%s/SNAPSHOT", b);
    mkdir(p, 0755);
    if (ok) {
        new_machine_id(id, sizeof id);
        snprintf(p, sizeof p, "%s/MACHINE.INI", b);
        ok = machine_ini_write(p, id, mgr_machine_hidden(install, from));
    }
    if (!ok) { rm_tree(b); say(err, cap, "Could not copy the machine's settings.", NULL); return EFI_DEVICE_ERROR; }
    serial_printf("[manager] '%s' cloned to '%s' (id %s · disks shared)\n", from, to, id);
    order_replace(install, NULL, to);
    mgr_write_machines_cfg(install);
    return EFI_SUCCESS;
}

/* ---- volumes and new images (also Setup ▶ Storage ▶ New Disk Image) ------------ */

UINT64 mgr_vol_free_mb(const char *path, BOOLEAN *sparse)
{
    struct statvfs v;
    struct statfs  f;
    *sparse = TRUE;
    if (!statfs(path, &f)) {
        unsigned long t = (unsigned long)f.f_type;
        if (t == 0x7366746eUL || t == 0x5346544eUL || t == 0x65735546UL   /* ntfs3 · ntfs · fuse (ntfs-3g) */
            || t == 0x2011BAB0UL || t == 0x4d44UL)                       /* exFAT · FAT */
            *sparse = FALSE;
    }
    if (statvfs(path, &v)) return 0;
    return ((UINT64)v.f_bavail * v.f_frsize) >> 20;
}

void mgr_default_disk_name(const char *dir, const char *machine, char letter, char *out, UINTN cap)
{
    /* <machine>-<letter>.IMG (DESIGN-INSTALL-LAYOUT.md §이름 · 만들기) — characters no
     * volume takes become '_' · a taken name gets -2, -3 … */
    char base[96];
    UINTN n = 0;
    for (const char *s = machine && machine[0] ? machine : "DISK"; *s && n + 1 < 64; s++)
        base[n++] = ((unsigned char)*s < 0x20 || strchr("/\\:*?\"<>|", *s)) ? '_' : *s;
    base[n] = 0;
    for (int k = 1; k < 100; k++) {
        if (k == 1) snprintf(out, cap, "%s-%c.IMG", base, letter);
        else        snprintf(out, cap, "%s-%c-%d.IMG", base, letter, k);
        char p[PATH_CAP + 128];
        snprintf(p, sizeof p, "%s/%s", dir ? dir : ".", out);
        if (access(p, F_OK)) return;
    }
}

/* §pool-rename — a pool image was renamed: `image = from` → `image = to` in every OTHER
 * machine's TOPOLOGY.INI · TOPOLOGY.DEFAULTS.INI of the install that pool belongs to
 * (<install>/disks → each <install>/machines/<name>).  The renaming machine's own files are its
 * Setup's to write (skip_dir = its folder).  A pool with no machines/ beside it (the
 * dev-box harness) has no one else to tell.  Returns how many files changed. */
static BOOLEAN rewrite_image_line(const char *path, const char *from, const char *to)
{
    static char in[65536], out[65536 + 4096];
    FILE *f = fopen(path, "rb");
    if (!f) return FALSE;
    size_t n = fread(in, 1, sizeof in - 1, f);
    fclose(f);
    in[n] = 0;
    size_t o = 0;
    BOOLEAN hit = FALSE;
    for (char *l = in; *l; ) {
        char *e = strchr(l, '\n');
        size_t len = e ? (size_t)(e - l + 1) : strlen(l);
        char *k = l;
        while (*k == ' ' || *k == '\t') k++;
        BOOLEAN done = FALSE;
        if (!strncasecmp(k, "image", 5)) {
            char *q = k + 5;
            while (*q == ' ' || *q == '\t') q++;
            if (*q == '=') {
                char *v = q + 1;
                while (*v == ' ' || *v == '\t') v++;
                size_t vl = strlen(from);
                char *end = v + vl;
                if (!strncmp(v, from, vl) && (*end == '\n' || *end == '\r' || *end == 0 || *end == ' ' || *end == '\t' || *end == ';')) {
                    o += (size_t)snprintf(out + o, sizeof out - o, "%.*s%s%.*s",
                                          (int)(v - l), l, to, (int)(len - (size_t)(end - l)), end);
                    hit = done = TRUE;
                }
            }
        }
        if (!done && o + len < sizeof out) { memcpy(out + o, l, len); o += len; }
        l += len;
    }
    return hit && write_file(path, out, o);
}

UINTN mgr_pool_rename_refs(const char *pool, const char *skip_dir, const char *from, const char *to)
{
    char inst[PATH_CAP], mdir[PATH_CAP + 16];
    snprintf(inst, sizeof inst, "%s", pool ? pool : "");
    char *s = strrchr(inst, '/');
    if (!s) return 0;
    *s = 0;
    snprintf(mdir, sizeof mdir, "%s/machines", inst);
    DIR *d = opendir(mdir);
    if (!d) return 0;
    /* realpath(…, NULL) allocates: a caller buffer must be PATH_MAX (FORTIFY aborts on less). */
    char *skip = skip_dir ? realpath(skip_dir, NULL) : NULL;
    UINTN changed = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char m[PATH_CAP + 300];
        snprintf(m, sizeof m, "%s/%s", mdir, e->d_name);
        char *rm = skip ? realpath(m, NULL) : NULL;
        BOOLEAN self = rm && !strcmp(rm, skip);
        free(rm);
        if (self) continue;
        static const char *const f[] = { "TOPOLOGY.INI", "TOPOLOGY.DEFAULTS.INI" };
        for (int i = 0; i < 2; i++) {
            char p[PATH_CAP + 340];
            snprintf(p, sizeof p, "%s/%s", m, f[i]);
            if (rewrite_image_line(p, from, to)) {
                changed++;
                serial_printf("[disk] %s: image = %s -> %s\n", p, from, to);
            }
        }
    }
    closedir(d);
    free(skip);
    return changed;
}

/* ---- §pool-refs — who names a pool image (DESIGN-INSTALL-LAYOUT.md §지우기) --------
 * A hard disk slot's `image = <name>` in [hdd.N] of TOPOLOGY.INI or TOPOLOGY.DEFAULTS.INI
 * (F9 goes back to the latter).  Pool names only — a volume ref (mbr: · gpt:) is not a
 * pool image. */
typedef void (*hdd_image_fn)(const char *image, void *ctx);

static void each_hdd_image(const char *mdir, hdd_image_fn fn, void *ctx)
{
    static const char *const files[] = { "TOPOLOGY.INI", "TOPOLOGY.DEFAULTS.INI" };
    for (int i = 0; i < 2; i++) {
        char p[PATH_CAP + 64], line[512];
        snprintf(p, sizeof p, "%s/%s", mdir, files[i]);
        FILE *f = fopen(p, "rb");
        if (!f) continue;
        BOOLEAN hdd = FALSE;
        while (fgets(line, sizeof line, f)) {
            char *k = line;
            while (*k == ' ' || *k == '\t') k++;
            if (*k == '[') { hdd = !strncasecmp(k, "[hdd.", 5); continue; }
            if (!hdd || strncasecmp(k, "image", 5)) continue;
            char *v = k + 5;
            while (*v == ' ' || *v == '\t') v++;
            if (*v != '=') continue;
            for (v++; *v == ' ' || *v == '\t'; v++) ;
            char *e = v + strcspn(v, ";\r\n");
            while (e > v && (e[-1] == ' ' || e[-1] == '\t')) e--;
            *e = 0;
            if (*v && !strchr(v, ':') && v[0] != '/') fn(v, ctx);
        }
        fclose(f);
    }
}

typedef struct { const char *img; BOOLEAN hit; } hit_ctx_t;
static void hit_cb(const char *image, void *ctx)
{
    hit_ctx_t *h = ctx;
    if (!strcasecmp(image, h->img)) h->hit = TRUE;      /* NTFS · exFAT fold case */
}

UINTN mgr_pool_users(const char *install, const char *skip_machine, const char *img, char *names, UINTN cap)
{
    if (names && cap) names[0] = 0;
    char mdir[PATH_CAP + 16];
    snprintf(mdir, sizeof mdir, "%s/machines", install);
    DIR *d = opendir(mdir);
    if (!d) return 0;
    UINTN n = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.' || (skip_machine && !strcmp(e->d_name, skip_machine))) continue;
        char m[PATH_CAP + 300];
        snprintf(m, sizeof m, "%s/%s", mdir, e->d_name);
        hit_ctx_t h = { img, FALSE };
        each_hdd_image(m, hit_cb, &h);
        if (!h.hit) continue;
        if (names && cap) {
            size_t l = strlen(names);
            snprintf(names + l, cap - l, "%s\"%s\"", n ? ", " : "", e->d_name);
        }
        n++;
    }
    closedir(d);
    return n;
}

const char *mgr_install_of_pool(const char *pool, char *out, UINTN cap)
{
    char m[PATH_CAP + 16];
    struct stat st;
    snprintf(out, cap, "%s", pool ? pool : "");
    char *s = strrchr(out, '/');
    if (!s) return NULL;
    *s = 0;
    snprintf(m, sizeof m, "%s/machines", out);
    return (!stat(m, &st) && S_ISDIR(st.st_mode)) ? out : NULL;
}

typedef struct { mgr_pool_disk_t *out; UINTN max, n; } own_ctx_t;
static void own_cb(const char *image, void *ctx)
{
    own_ctx_t *o = ctx;
    for (UINTN i = 0; i < o->n; i++) if (!strcasecmp(o->out[i].name, image)) return;
    if (o->n < o->max) snprintf(o->out[o->n++].name, sizeof o->out[0].name, "%s", image);
}

UINTN mgr_machine_pool_disks(const char *install, const char *machine, mgr_pool_disk_t *out, UINTN max)
{
    char m[PATH_CAP + 300], pool[PATH_CAP + 16];
    snprintf(m, sizeof m, "%s/machines/%s", install, machine);
    snprintf(pool, sizeof pool, "%s/disks", install);
    own_ctx_t o = { out, max, 0 };
    each_hdd_image(m, own_cb, &o);
    UINTN k = 0;
    for (UINTN i = 0; i < o.n; i++) {
        char p[PATH_CAP + 300];
        struct stat st;
        snprintf(p, sizeof p, "%s/%s", pool, out[i].name);
        if (stat(p, &st) || !S_ISREG(st.st_mode)) continue;          /* gone already */
        mgr_pool_disk_t d = out[i];
        d.bytes = (UINT64)st.st_size;
        d.users = mgr_pool_users(install, machine, d.name, d.who, sizeof d.who);
        out[k++] = d;
    }
    return k;
}

EFI_STATUS mgr_delete_pool_disk(const char *install, const char *name, char *err, UINTN cap)
{
    char p[PATH_CAP + 300], side[PATH_CAP + 310];
    snprintf(p, sizeof p, "%s/disks/%s", install, name);
    if (unlink(p)) { say(err, cap, "Cannot delete the disk image (%s).", strerror(errno)); return EFI_ACCESS_DENIED; }
    snprintf(side, sizeof side, "%s.osaw", p);                     /* §pool-gen — its history too */
    unlink(side);
    serial_printf("[disk] deleted %s\n", p);
    return EFI_SUCCESS;
}

/* ---- §copy-disk — copy a disk image on a worker thread --------------------- */


static struct {
    pthread_t th;
    int       state;            /* 0 none · 1 running · 2 done · 3 failed (atomic) */
    UINT64    total, done;      /* bytes (atomic) */
    BOOLEAN   sparse;
    char      src[PATH_CAP], tmp[PATH_CAP + 16], dst[PATH_CAP], name[256], why[160];
} g_cp;

BOOLEAN mgr_disk_name_ok(const char *in, const char *like, char *out, UINTN cap, char *err, UINTN errcap)
{
    UINTN n = 0;
    while (*in == ' ') in++;
    for (; in[n] && n + 5 < cap; n++) out[n] = in[n];
    while (n && out[n - 1] == ' ') n--;
    out[n] = 0;
    if (!n || out[0] == '.' || n > 64) {
        say(err, errcap, "Give it a name (up to 64 letters, not starting with a dot).", NULL); return FALSE;
    }
    for (UINTN i = 0; i < n; i++)
        if ((unsigned char)out[i] < 0x20 || strchr("/\\:*?\"<>|", out[i])) {
            say(err, errcap, "A name cannot have / \\ : * ? \" < > | in it.", NULL); return FALSE;
        }
    if (!strchr(out, '.')) {                       /* no extension typed: the original's */
        const char *ext = like ? strrchr(like, '.') : NULL;
        if (!ext) ext = like ? "" : ".IMG";
        if (strlen(out) + strlen(ext) < cap) strcat(out, ext);
    }
    return TRUE;
}

EFI_STATUS mgr_rename_disk_image(const char *dir, const char *from, const char *to,
                                 char *to_out, UINTN to_cap, char *err, UINTN errcap)
{
    char name[256], a[PATH_CAP], b[PATH_CAP];
    if (!mgr_disk_name_ok(to, from, name, sizeof name, err, errcap)) return EFI_INVALID_PARAMETER;
    if (__atomic_load_n(&g_cp.state, __ATOMIC_ACQUIRE) == 1) {
        say(err, errcap, "A disk copy is still running - rename after it is done.", NULL); return EFI_NOT_READY;
    }
    snprintf(a, sizeof a, "%s/%s", dir, from);
    snprintf(b, sizeof b, "%s/%s", dir, name);
    if (!strcmp(a, b)) { if (to_out) snprintf(to_out, to_cap, "%s", name); return EFI_SUCCESS; }
    /* Same name but for letter case: a case-folding volume (NTFS · exFAT) says it exists. */
    if (strcasecmp(from, name) && !access(b, F_OK)) {
        say(err, errcap, "%s is already there - pick another name.", name); return EFI_ACCESS_DENIED;
    }
    if (rename(a, b)) { say(err, errcap, "Cannot rename the file (%s).", strerror(errno)); return EFI_ACCESS_DENIED; }
    serial_printf("[disk] renamed %s -> %s\n", a, b);
    {   /* §pool-gen — its write history (.osaw) goes with it */
        char sa[PATH_CAP + 8], sb[PATH_CAP + 8];
        snprintf(sa, sizeof sa, "%s.osaw", a);
        snprintf(sb, sizeof sb, "%s.osaw", b);
        if (!access(sa, F_OK) && rename(sa, sb)) serial_printf("[disk] ★%s not renamed\n", sa);
    }
    if (to_out) snprintf(to_out, to_cap, "%s", name);
    return EFI_SUCCESS;
}


static void *copy_worker(void *arg)
{
    (void)arg;
    int in = open(g_cp.src, O_RDONLY), out = -1, e = 0;
    if (in < 0) { e = errno; goto fail; }
    out = open(g_cp.tmp, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (out < 0) { e = errno; goto fail; }
    off_t end = (off_t)g_cp.total, pos = 0;
    while (pos < end) {
        off_t data = pos, hole = end;
        if (g_cp.sparse) {                 /* skip holes — the copy keeps them holes */
            data = lseek(in, pos, SEEK_DATA);
            if (data < 0) { if (errno == ENXIO) break; data = pos; hole = end; }
            else { hole = lseek(in, data, SEEK_HOLE); if (hole < 0) hole = end; }
        }
        off_t o_in = data, o_out = data;
        while (o_in < hole) {
            size_t chunk = (size_t)((hole - o_in) > (64 << 20) ? (64 << 20) : (hole - o_in));
            ssize_t n = copy_file_range(in, &o_in, out, &o_out, chunk, 0);
            if (n < 0 && (errno == EXDEV || errno == ENOSYS || errno == EOPNOTSUPP || errno == EINVAL)) {
                static char buf[1 << 20];          /* plain read/write fallback */
                size_t c = chunk > sizeof buf ? sizeof buf : chunk;
                n = pread(in, buf, c, o_in);
                if (n > 0) { ssize_t w = pwrite(out, buf, (size_t)n, o_out); if (w != n) { e = w < 0 ? errno : ENOSPC; goto fail; } o_in += n; o_out += n; }
            } else if (n > 0) {
                /* copy_file_range moved the offsets */
            }
            if (n < 0) { e = errno; goto fail; }
            if (n == 0) break;
            __atomic_store_n(&g_cp.done, (UINT64)o_in, __ATOMIC_RELAXED);
        }
        pos = hole;
    }
    if (ftruncate(out, end)) { e = errno; goto fail; }      /* a trailing hole */
    if (fsync(out)) { e = errno; goto fail; }
    close(out); out = -1; close(in); in = -1;
    if (!access(g_cp.dst, F_OK)) { e = EEXIST; goto fail; }
    if (rename(g_cp.tmp, g_cp.dst)) { e = errno; goto fail; }
    serial_printf("[disk] copied %s -> %s\n", g_cp.src, g_cp.dst);
    __atomic_store_n(&g_cp.done, g_cp.total, __ATOMIC_RELAXED);
    __atomic_store_n(&g_cp.state, 2, __ATOMIC_RELEASE);
    return NULL;
fail:
    if (out >= 0) close(out);
    if (in >= 0) close(in);
    unlink(g_cp.tmp);
    snprintf(g_cp.why, sizeof g_cp.why, "%s", strerror(e));
    serial_printf("[disk] copy %s -> %s FAILED: %s\n", g_cp.src, g_cp.dst, g_cp.why);
    __atomic_store_n(&g_cp.state, 3, __ATOMIC_RELEASE);
    return NULL;
}

EFI_STATUS mgr_copy_disk_start(const char *dir, const char *src, const char *dst,
                               char *dst_out, UINTN dst_cap, char *err, UINTN errcap)
{
    if (__atomic_load_n(&g_cp.state, __ATOMIC_ACQUIRE) == 1) {
        say(err, errcap, "Another disk copy is still running.", NULL); return EFI_NOT_READY;
    }
    if (g_cp.state) pthread_join(g_cp.th, NULL);       /* a finished one not polled yet */
    g_cp.state = 0;

    char name[256];
    if (!mgr_disk_name_ok(dst, src, name, sizeof name, err, errcap)) return EFI_INVALID_PARAMETER;

    struct stat st;
    snprintf(g_cp.src, sizeof g_cp.src, "%s/%s", dir, src);
    snprintf(g_cp.dst, sizeof g_cp.dst, "%s/%s", dir, name);
    snprintf(g_cp.tmp, sizeof g_cp.tmp, "%s/.%s.copying", dir, name);
    if (stat(g_cp.src, &st)) { say(err, errcap, "Cannot read the file (%s).", strerror(errno)); return EFI_NOT_FOUND; }
    if (!access(g_cp.dst, F_OK)) { say(err, errcap, "%s is already there - pick another name.", name); return EFI_ACCESS_DENIED; }

    BOOLEAN sparse;
    UINT64 free_mb = mgr_vol_free_mb(dir, &sparse);
#ifdef _WIN32
    UINT64 need = (UINT64)st.st_size;                   /* (no st_blocks — and no sparse copy: mgr_vol_free_mb says so) */
    (void)sparse;
#else
    UINT64 need = sparse ? (UINT64)st.st_blocks * 512 : (UINT64)st.st_size;
#endif
    if ((need >> 20) + MGR_VOL_RESERVE_MB > free_mb) {
        say(err, errcap, "Not enough free space on the volume for the copy.", NULL); return EFI_VOLUME_FULL;
    }
    g_cp.sparse = sparse;
    g_cp.total  = (UINT64)st.st_size;
    g_cp.done   = 0;
    snprintf(g_cp.name, sizeof g_cp.name, "%s", name);
    g_cp.state  = 1;
    if (pthread_create(&g_cp.th, NULL, copy_worker, NULL)) {
        g_cp.state = 0; say(err, errcap, "Cannot start the copy.", NULL); return EFI_OUT_OF_RESOURCES;
    }
    if (dst_out) snprintf(dst_out, dst_cap, "%s", name);
    serial_printf("[disk] copying %s -> %s (%llu MB)\n", g_cp.src, g_cp.dst, (unsigned long long)(g_cp.total >> 20));
    return EFI_SUCCESS;
}

int mgr_copy_disk_poll(UINT32 *pct, char *msg, UINTN cap)
{
    int st = __atomic_load_n(&g_cp.state, __ATOMIC_ACQUIRE);
    if (st == 1) {
        UINT64 d = __atomic_load_n(&g_cp.done, __ATOMIC_RELAXED);
        if (pct) *pct = g_cp.total ? (UINT32)(d * 100 / g_cp.total) : 0;
        if (msg) snprintf(msg, cap, "%s", g_cp.name);
        return 1;
    }
    if (st == 2 || st == 3) {
        pthread_join(g_cp.th, NULL);
        if (msg) snprintf(msg, cap, "%s", st == 2 ? g_cp.name : g_cp.why);
        g_cp.state = 0;
        return st;
    }
    return 0;
}

/* ---- §create-busy — making on a worker, so the screen goes on ------------------- */

static void *create_worker(void *arg)
{
    (void)arg;
    if (g_mk.machine) g_mk.st = mgr_create(g_mk.install, &g_mk.n, g_mk.err, sizeof g_mk.err);
    else g_mk.st = image_make(g_mk.dir, g_mk.name, g_mk.bytes, NULL, g_mk.err, sizeof g_mk.err) ? EFI_SUCCESS : EFI_DEVICE_ERROR;
    __atomic_store_n(&g_mk.state, 2, __ATOMIC_RELEASE);
    return NULL;
}

static EFI_STATUS create_go(char *err, UINTN cap)
{
    g_mk.err[0] = 0;
    g_mk.cancel = 0;
    g_mk.total = 0;
    g_mk.state = 1;
    if (pthread_create(&g_mk.th, NULL, create_worker, NULL)) {
        g_mk.state = 0; say(err, cap, "Cannot start (%s).", strerror(errno)); return EFI_OUT_OF_RESOURCES;
    }
    return EFI_SUCCESS;
}

static BOOLEAN create_busy(char *err, UINTN cap)
{
    if (!__atomic_load_n(&g_mk.state, __ATOMIC_ACQUIRE)) return FALSE;
    say(err, cap, "Another disk image is still being made.", NULL);
    return TRUE;
}

EFI_STATUS mgr_create_start(const char *install, const mgr_new_t *n, char *err, UINTN cap)
{
    if (create_busy(err, cap)) return EFI_NOT_READY;
    snprintf(g_mk.install, sizeof g_mk.install, "%s", install);
    g_mk.n = *n;
    g_mk.machine = TRUE;
    return create_go(err, cap);
}

EFI_STATUS mgr_new_disk_start(const char *dir, UINT32 mb, const char *name, char *name_out, UINTN cap, char *err, UINTN errcap)
{
    char p[PATH_CAP + 300];
    if (!dir || !*dir) { say(err, errcap, "There is no disk pool (OSA_POOL) to put it in.", NULL); return EFI_NOT_FOUND; }
    if (create_busy(err, errcap)) return EFI_NOT_READY;
    if (!mgr_disk_name_ok(name, NULL, g_mk.name, sizeof g_mk.name, err, errcap)) return EFI_INVALID_PARAMETER;
    mkdir(dir, 0755);
    snprintf(p, sizeof p, "%s/%s", dir, g_mk.name);
    if (!access(p, F_OK)) { say(err, errcap, "%s is already there - pick another name.", g_mk.name); return EFI_ACCESS_DENIED; }
    snprintf(g_mk.dir, sizeof g_mk.dir, "%s", dir);
    g_mk.bytes = (UINT64)mb << 20;
    g_mk.machine = FALSE;
    snprintf(name_out, cap, "%s", g_mk.name);
    return create_go(err, errcap);
}

BOOLEAN mgr_create_poll(EFI_STATUS *st, char *err, UINTN cap)
{
    if (__atomic_load_n(&g_mk.state, __ATOMIC_ACQUIRE) != 2) return FALSE;
    pthread_join(g_mk.th, NULL);
    g_mk.state = 0;
    *st = g_mk.st;
    snprintf(err, cap, "%s", g_mk.err);
    return TRUE;
}

BOOLEAN mgr_create_progress(char *out, UINTN cap)
{
    UINT64 total = __atomic_load_n(&g_mk.total, __ATOMIC_ACQUIRE), done = __atomic_load_n(&g_mk.done, __ATOMIC_RELAXED);
    UINT64 ms = now_ms() - __atomic_load_n(&g_mk.t0, __ATOMIC_RELAXED);
    if (!total || done > total) return FALSE;
    int n = snprintf(out, cap, "%u %%", (unsigned)(done * 100 / total));
    if (ms > 3000 && done) {
        UINT64 left = (UINT64)((double)(total - done) / (double)done * (double)ms / 1000.0);
        if (left >= 5400)     snprintf(out + n, cap - n, ", about %u hours left", (unsigned)((left + 1800) / 3600));
        else if (left >= 90)  snprintf(out + n, cap - n, ", about %u min left", (unsigned)((left + 30) / 60));
        else                  snprintf(out + n, cap - n, ", about %u s left", (unsigned)left);
    }
    return TRUE;
}

void mgr_create_cancel(void) { __atomic_store_n(&g_mk.cancel, 1, __ATOMIC_RELEASE); }

/* Before the program ends (reset.c): a disk copy finishes first; an image being filled is given up (it can take hours). */
void mgr_copy_disk_drain(void)
{
    if (__atomic_load_n(&g_mk.state, __ATOMIC_ACQUIRE) == 1) {
        fprintf(stderr, "[manager] a machine or disk image was being made - stopping it\n");
        mgr_create_cancel();
        pthread_join(g_mk.th, NULL);
        g_mk.state = 0;
    }
    if (__atomic_load_n(&g_cp.state, __ATOMIC_ACQUIRE) != 1) return;
    fprintf(stderr, "[disk] waiting for the disk copy to %s to finish\n", g_cp.name);
    pthread_join(g_cp.th, NULL);
    g_cp.state = 0;
}
