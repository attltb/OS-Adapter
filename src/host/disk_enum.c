/*
 * host/disk_enum.c — kernel block-device enumeration for the host_disk model
 * (DESIGN-LINUX-KVM-PIVOT section 5.1 host_disk TRANSFORM).
 *
 * Bare metal enumerated physical disks via our own ATA/AHCI/NVMe/USB-MSC drivers
 * (5.1 REMOVE).  On the Linux/KVM pivot the kernel owns disk enumeration, so we
 * read its block-device list and register each as a host_disk -- preserving the
 * host_disk MODEL (the GPT / OS Adapter-instance scan, and the disk table the Setup
 * Storage Configuration, the fs_volume picker, and guest passthrough all ride
 * on).  ONLY the enumeration SOURCE changes: the kernel's block layer (sysfs)
 * instead of our drivers.  Without this, host_disk sees only the booted instance's
 * own disk, so instances / data partitions on OTHER disks are invisible.
 *
 * Device selection:
 *   - appliance : walk /sys/block for whole disks (sd, nvme, vd, mmcblk, hd),
 *                 skipping virtual/optical devices (loop, ram, dm, zram, sr, md).
 *   - dev-box   : scanning the developer's real disks (their system disk!) would
 *                 expose them to the guest, so enumeration is restricted to an
 *                 explicit KVM_HOST_DISKS list -- comma-separated paths (image
 *                 files or block devices), each optionally tagged ":usb" to mark
 *                 it as a USB stick (for the future USB routing policy).  Unset
 *                 means enumerate nothing extra.
 *
 * USB-ness: detected from the sysfs transport (the device path crosses a USB
 * controller) or the dev-box ":usb" tag, and logged.  Wiring it to the USB media
 * policy (looks_floppy / looks_cd content classification -> CD/FDD routing) is a
 * downstream step; this foundation only restores the enumeration it rides on.
 *
 * Linux-hosted: excluded from the freestanding EFI build (like host/disk_blockdev.c).
 */
#define _GNU_SOURCE
#include "tools/host_disk.h"
#include "tools/serial.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <limits.h>
#include <unistd.h>

/* Read a one-line sysfs attribute into buf (NUL-terminated, whitespace at both ends
 * stripped — a stick may call itself « USB» · « SanDisk 3.2Gen1»).  Returns 0 on success. */
static int sysfs_read(const char *path, char *buf, size_t cap)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    size_t n = fread(buf, 1, cap - 1, f);
    fclose(f);
    buf[n] = 0;
    while (n && (buf[n - 1] == '\n' || buf[n - 1] == ' ' || buf[n - 1] == '\t'))
        buf[--n] = 0;
    size_t s = 0;
    while (buf[s] == ' ' || buf[s] == '\t') s++;
    if (s) memmove(buf, buf + s, n - s + 1);
    return 0;
}

/* USB transport check: the real sysfs path of /sys/block/<name> crosses a USB
 * controller (.../usbN/.../block/<name>). */
static BOOLEAN sysfs_is_usb(const char *name)
{
#ifdef _WIN32
    (void)name;
    return FALSE;                                   /* no sysfs (§win-box reads the bus from the disk itself) */
#endif
    char link[PATH_MAX], real[PATH_MAX];
    snprintf(link, sizeof link, "/sys/block/%s", name);
    if (!realpath(link, real)) return FALSE;
    return strstr(real, "/usb") != NULL;
}

/* new-qemu attaches the ini's USB-class secondary disks as virtio-blk (chosen
 * over usb-storage, which races); virtio has no USB transport so sysfs_is_usb
 * would miss it.  run-disk-qemu.sh therefore tags those disks with the virtio
 * serial OSADAPTER_USB, exposed at /sys/block/<name>/serial — recover the ":usb"
 * intent here so new-qemu auto-mounts identically to the dev-box (parity). */
static BOOLEAN sysfs_serial_is(const char *name, const char *want)
{
    char attr[200], val[64];
    snprintf(attr, sizeof attr, "/sys/block/%s/serial", name);
    return sysfs_read(attr, val, sizeof val) == 0 && strcmp(val, want) == 0;
}
static BOOLEAN sysfs_serial_marks_usb(const char *name) { return sysfs_serial_is(name, "OSADAPTER_USB"); }

/* §usb-auto — the facts guest/usb/usb_auto.c goes by. */
static void usb_facts(host_disk_t *d, const char *path)
{
    d->usb_id[0] = d->usb_dev[0] = d->vendor[0] = 0;
    d->exfat = FALSE;
    if (!d->is_usb) return;
    static UINT8 b[512];                                  /* one enumerating thread at a time */
    if (!EFI_ERROR(host_disk_read(d, 0, 1, b))) {
        UINT32 lba = 0;
        for (int i = 0; i < 4 && !d->is_gpt && !lba; i++)
            if (b[446 + i * 16 + 4] == 0x07) memcpy(&lba, b + 446 + i * 16 + 8, 4);
        d->exfat = !memcmp(b + 3, "EXFAT   ", 8) ||
                   (lba && !EFI_ERROR(host_disk_read(d, lba, 1, b)) && !memcmp(b + 3, "EXFAT   ", 8));
    }
#ifndef _WIN32
    const char *name = path + 5;
    if (strncmp(path, "/dev/", 5) || !sysfs_is_usb(name)) return;
    char link[PATH_MAX], real[PATH_MAX], v[64], vid[8] = "", pid[8] = "", ser[48] = "";
    snprintf(link, sizeof link, "/sys/block/%s/device/vendor", name);
    if (sysfs_read(link, v, sizeof v) == 0 && strcmp(v, "USB"))      /* «USB» names nobody */
        snprintf(d->vendor, sizeof d->vendor, "%.8s", v);
    snprintf(link, sizeof link, "/sys/block/%s", name);
    if (!realpath(link, real)) return;
    char *l = strstr(real, "/block/");                    /* …/6:0:0:<lun>/block/sdb */
    if (!l) return;
    *l = 0;
    int lun = 0;
    char *c = strrchr(real, ':');
    if (c) lun = atoi(c + 1);
    for (char *s; (s = strrchr(real, '/')) && s > real; *s = 0) {      /* up to the USB device itself */
        snprintf(link, sizeof link, "%.4000s/idVendor", real);
        if (sysfs_read(link, vid, sizeof vid)) continue;
        snprintf(link, sizeof link, "%.4000s/idProduct", real);
        (void)sysfs_read(link, pid, sizeof pid);
        snprintf(link, sizeof link, "%.4000s/serial", real);
        (void)sysfs_read(link, ser, sizeof ser);
        break;
    }
    if (vid[0]) snprintf(d->usb_dev, sizeof d->usb_dev, "%s:%s%s%s", vid, pid, ser[0] ? ":" : "", ser);
    if (vid[0] && ser[0])
        snprintf(d->usb_id, sizeof d->usb_id, "%s:%s:%s:%d:%llu", vid, pid, ser, lun, (unsigned long long)d->total_sectors);
#else
    (void)path;
#endif
}

/* host_disk_register_blockdev already set type/total_sectors/block_size and a
 * path-as-model.  For a /dev/<name> device, upgrade the model from sysfs.
 * Returns whether the device is USB (sysfs transport, or the dev-box tag). */
static BOOLEAN populate_metadata(host_disk_t *d, const char *path, BOOLEAN force_usb)
{
    if (strncmp(path, "/dev/", 5) != 0)
        return force_usb;                 /* dev-box image file: no sysfs */

    const char *name = path + 5;
    char attr[160], val[64];
    snprintf(attr, sizeof attr, "/sys/block/%s/device/model", name);
    char path_val[200];
    const char *pick = NULL;
    if (sysfs_read(attr, val, sizeof val) == 0 && val[0]) pick = val;
    else {
        /* A loop device (dev-box library disks): the file behind it, by name. */
        snprintf(attr, sizeof attr, "/sys/block/%s/loop/backing_file", name);
        if (sysfs_read(attr, path_val, sizeof path_val) == 0 && path_val[0]) {
            pick = path_val;
            for (const char *q = path_val; *q; q++) if (*q == '/' && q[1]) pick = q + 1;
        }
    }
    if (!pick && strncmp(name, "vd", 2) == 0) pick = "Virtual Disk";   /* virtio: no model attr */
    if (pick) {
        size_t i = 0;
        for (; pick[i] && i < sizeof d->model - 1; i++) d->model[i] = pick[i];
        d->model[i] = 0;
    }
    return force_usb || sysfs_is_usb(name) || sysfs_serial_marks_usb(name);
}

/* The disk we run from is registered by itself (vmm_test.c vmm_attach_storage_host): only its name. */
void host_disk_enum_model(host_disk_t *d, const char *path) { (void)populate_metadata(d, path, FALSE); }

/* §usb-live — the same for a disk plugged in while we run (host/disk_hotplug.c), before its entry can be seen. */
void disk_classify_host_disk(host_disk_t *hd);      /* guest/disk/disk.c */
void host_disk_enum_fill(host_disk_t *d, const char *path)
{
    d->is_usb = populate_metadata(d, path, FALSE);
    usb_facts(d, path);
    d->media_discard = !strncmp(path, "/dev/", 5) && sysfs_serial_is(path + 5, "OSADAPTER_DISCARD");
    disk_classify_host_disk(d);
}

static void register_one(const char *path, BOOLEAN force_usb, BOOLEAN discard,
                         const char *cow)
{
    host_blockdev_set_next_cow(cow);                      /* §lib-cow (before the scan reads it) */
    host_disk_t *d = host_disk_register_blockdev(path);   /* registers + GPT/instance scan */
    host_blockdev_set_next_cow(NULL);
    if (!d) {
        fprintf(stderr, "[host-disk-enum] could not register %s\n", path);
        return;
    }
    BOOLEAN usb = populate_metadata(d, path, force_usb);
    d->is_usb = usb;
    usb_facts(d, path);
    /* is_usb = gate for content-based auto-mount routing (disk.c) */
    d->media_discard = discard ||
        (!strncmp(path, "/dev/", 5) && sysfs_serial_is(path + 5, "OSADAPTER_DISCARD"));
    fprintf(stderr, "[host-disk-enum] %s: %llu sectors, model=%s%s%s%s\n",
            path, (unsigned long long)d->total_sectors, d->model,
            usb ? " (USB)" : "", d->media_discard ? " (media: writes -> overlay)" : "",
            d->is_host_disk ? " (OS Adapter boot disk)" : "");
}

void host_blockdev_set_next_fd(int fd);
/* A «:» that starts one of the tags below — the only «:» that splits a token.  A path may hold its own: a Windows
 * drive letter (tools/wnew.sh hands «D:/…/doskit.img:usb:cow=C:/…/doskit.img.cow»).  (Until 2026-11-27 the tags were
 * peeled off from the right at every «:», and a drive letter in a :cow= path ended the peeling there.) */
static char *next_tag(char *s)
{
    for (char *c = strchr(s, ':'); c; c = strchr(c + 1, ':')) {
        const char *t = c + 1;
        if ((!strncmp(t, "usb", 3) && (t[3] == ':' || !t[3])) || (!strncmp(t, "discard", 7) && (t[7] == ':' || !t[7])) ||
            !strncmp(t, "cow=", 4) || !strncmp(t, "fd=", 3) || !strncmp(t, "h=", 2) || !strncmp(t, "v=", 2))
            return c;
    }
    return NULL;
}

/* dev-box: parse "path[:usb][:discard][:cow=<ovl>][:fd=N],..." from KVM_HOST_DISKS (tags in
 * any order).  :cow — a guest-slot library disk with a copy-on-write overlay
 * instead of a per-run copy (§lib-cow, tools/run-lib-disks.sh). */
static void enumerate_from_env(char *list)
{
    char *save = NULL;
    for (char *tok = strtok_r(list, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        while (*tok == ' ') tok++;
        BOOLEAN usb = FALSE, discard = FALSE;
        const char *cow = NULL;
        int fd = -1;
        char *tag = next_tag(tok);
        if (tag) *tag++ = 0;                         /* tok = the path alone */
        while (tag) {
            char *nx = next_tag(tag);
            if (nx) *nx++ = 0;
            if      (strcmp(tag, "usb") == 0)      usb = TRUE;
            else if (strcmp(tag, "discard") == 0)  discard = TRUE;
            else if (strncmp(tag, "cow=", 4) == 0) cow = tag + 4;
            else if (strncmp(tag, "fd=", 3) == 0)  fd = atoi(tag + 3);   /* §box: opened for us (pkexec) */
#ifdef _WIN32
            /* §win-box: the disk handle UAC's osa-install gave the Manager (inherited) · :v= its volume locks (the
             * Manager's to close) */
            else if (strncmp(tag, "h=", 2) == 0)   fd = osa_win_fd_from_handle(strtoull(tag + 2, NULL, 16));
#endif
            tag = nx;                                /* (:v= — the Manager's to close: nothing here) */
        }
#ifdef _WIN32
        char wmodel[80];
        int wusb = 0;
        if (fd >= 0 && osa_win_disk_info(fd, wmodel, sizeof wmodel, &wusb) == 0 && wusb) usb = TRUE;
#endif
        if (*tok) { host_blockdev_set_next_fd(fd); register_one(tok, usb, discard, cow); host_blockdev_set_next_fd(-1); }
#ifdef _WIN32
        if (fd >= 0) {                              /* the model (the drive's own name), then our copy goes */
            for (UINTN i = 0; wmodel[0] && i < host_disk_count(); i++) {
                host_disk_t *d = host_disk_get(i);
                const char *p = d ? host_disk_blockdev_path(d) : NULL;
                if (p && !strcmp(p, tok)) snprintf(d->model, sizeof d->model, "%s", wmodel);
            }
            close(fd);
        }
#endif
    }
}

/* appliance: walk /sys/block for whole disks. */
BOOLEAN host_disk_is_whole_name(const char *n)
{
    if (!strncmp(n, "loop", 4) || !strncmp(n, "ram", 3) || !strncmp(n, "dm-", 3) ||
        !strncmp(n, "zram", 4) || !strncmp(n, "sr", 2) || !strncmp(n, "md", 2))
        return FALSE;
    return n[0] == 's' || n[0] == 'v' || n[0] == 'h' ||
           !strncmp(n, "nvme", 4) || !strncmp(n, "mmcblk", 6);
}

/* Already in the host_disk table? (the boot disk is registered before this scan
 * runs — don't register it a second time, which would show the guest two of it). */
static BOOLEAN already_registered(const char *path)
{
    for (UINTN i = 0; i < host_disk_count(); i++) {
        host_disk_t *d = host_disk_get(i);
        const char *p = d ? host_disk_blockdev_path(d) : NULL;
        if (p && strcmp(p, path) == 0) return TRUE;
    }
    return FALSE;
}

/* §sata-bg (2026-12-17) — the appliance's /init starts us as soon as the install disk is there and goes on probing
 * the SATA ports in the background; $SATA_SCAN exists until every port has answered.  Whoever lists this computer's
 * disks wants all of them (a passthrough slot, Setup's and the Manager's lists), so the list waits for that — by
 * then a picture is up (POST «Scanning Host Disks» · the Manager).  Bounded: a disk that does not answer must not
 * hold the machine. */
static void wait_sata_scan(void)
{
#ifndef _WIN32
    const char *mark = getenv("SATA_SCAN");
    if (!mark || !*mark) return;
    int ms = 0;
    while (access(mark, F_OK) == 0 && ms < 15000) { usleep(10000); ms += 10; }
    if (ms) serial_printf("[host-disk-enum] waited %d ms for the SATA scan%a\n", (INT64)ms,
                          ms >= 15000 ? " - still running, going on without it" : "");
#endif
}

static void enumerate_from_sysblock(void)
{
#ifdef _WIN32
    /* §win-box: a machine gets its disks only through KVM_HOST_DISKS (the Manager's box_prepare).  §win-pick: Setup
     * opened from the Manager (OSA_SETUP_ONLY · no machine runs) lists this computer's disks by identity alone, for
     * the passthrough choice — nothing reads or writes them (that needs the administrator: the Start does it). */
    if (!getenv("OSA_SETUP_ONLY")) {
        fprintf(stderr, "[host-disk-enum] Windows: no KVM_HOST_DISKS - no disk of this computer\n");
        return;
    }
    extern host_disk_t *host_disk_register_info(const char *, UINT64, BOOLEAN, UINT32, const UINT8 *, const char *,
                                                BOOLEAN, BOOLEAN);
    for (int n = 0; n < 32; n++) {
        unsigned long long bytes; int gpt, usb, sys; unsigned sig; unsigned char guid[16]; char model[64], path[40];
        if (osa_win_disk_query(n, &bytes, &gpt, &sig, guid, model, sizeof model, &usb, &sys) != 0 || bytes < 512) continue;
        snprintf(path, sizeof path, "\\\\.\\PhysicalDrive%d", n);
        host_disk_register_info(path, bytes, gpt ? TRUE : FALSE, sig, guid, model[0] ? model : "Disk",
                                usb ? TRUE : FALSE, sys ? TRUE : FALSE);
        fprintf(stderr, "[host-disk-enum] %s: %llu MB %s%s%s\n", path, bytes >> 20, model,
                usb ? " (USB)" : "", sys ? " (Windows is on it - not offered)" : "");
    }
    return;
#endif
    wait_sata_scan();
    DIR *dir = opendir("/sys/block");
    if (!dir) { fprintf(stderr, "[host-disk-enum] /sys/block unavailable\n"); return; }
    struct dirent *e;
    while ((e = readdir(dir))) {
        if (e->d_name[0] == '.' || !host_disk_is_whole_name(e->d_name)) continue;
        char dev[280];
        snprintf(dev, sizeof dev, "/dev/%s", e->d_name);
        if (already_registered(dev)) continue;        /* skip the boot disk */
        register_one(dev, FALSE, FALSE, NULL);         /* USB / discard auto-detected via sysfs */
    }
    closedir(dir);
}

/* Enumerate the kernel's block devices into the host_disk table.  Called after
 * the boot disk is registered (boot-disk identity is resolved separately).
 *
 * This only decides which disks the APP knows about (Setup, the file picker,
 * the IDE menu).  Which of them reach the GUEST is the installation's own
 * config — TOPOLOGY.INI slots and SETUP.INI's usb_auto_* policy — not this.
 *
 *   KVM_HOST_DISKS unset          the machine itself (the appliance): every
 *                                 block device under /sys/block
 *   KVM_HOST_DISKS=<path[:usb],…> a dev harness: exactly these (fixture
 *                                 images standing in for extra disks)
 *   KVM_HOST_DISKS=none / empty   a dev harness with no extra disks: nothing
 *
 * ★The dev-box's safety is the harness always SETTING it — every harness takes
 * it from `tools/config.py kvm-host-disks`, which says `none` rather than
 * nothing.  A bare VMM run with the variable absent scans the developer's
 * real disks, and says so on the first line below. */
void host_disk_enumerate_kernel(void)
{
    const char *env = getenv("KVM_HOST_DISKS");
    if (!env) {
        serial_printf("[host-disk-enum] KVM_HOST_DISKS unset -- enumerating every "
                      "block device (/sys/block)\n");
        enumerate_from_sysblock();
        return;
    }
    if (!*env || !strcmp(env, "none")) return;
    char *copy = strdup(env);
    if (copy) { enumerate_from_env(copy); free(copy); }
}
