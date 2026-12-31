/*
 * host/disk_hotplug.c — this computer's disks come and go while the guest runs (§usb-live).
 *
 * host/disk_enum.c lists them once, at the start.  From usb_ports.c's start on this thread keeps the list true: the
 * kernel announces every block device on the uevent socket, and each announcement (settled for a moment) is answered by
 * reading /sys/block again and comparing — a lost or repeated message changes nothing.  A disk that went away loses its
 * entry at once (its descriptor is closed: the guest's next request fails, as on a pulled stick); a new one is
 * identified here, off the vCPU, and then shown.  Which guest port it belongs on is usb_ports.c's question.
 *
 * `diskseq` (one number per disk ever attached) tells a stick swapped for another under the same sdX name, and a card
 * put into a reader, from no change.
 *
 * A harness / box run (KVM_HOST_DISKS set) hands us its disks opened: there only the going is followed.
 */
#define _GNU_SOURCE
#include "tools/host_disk.h"

#ifdef _WIN32
void host_disk_hotplug_start(void) { }
void host_disk_hotplug_ui_tick(void) { }
#else
#include "fs/volume.h"
#include "guest/disk/disk.h"
#include "guest/usb/usb_ports.h"
#include "tools/serial.h"

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <linux/netlink.h>

BOOLEAN host_disk_is_whole_name(const char *n);          /* disk_enum.c */
void pxh_disk_unmount_all(const char *disk_path);        /* fs/posix_host.c */
int  pxh_probe_id(const char *disk_path, unsigned long long lba, char *label, size_t label_cap, char *type, size_t type_cap);

#define KNOWN_MAX 48
typedef struct {
    char               name[32];
    unsigned long long seq, sectors;
    host_disk_t       *hd;                                /* NULL = seen, not ours to use (no medium · open failed) */
    BOOLEAN            used, seen;
} known_t;
static known_t g_known[KNOWN_MAX];
static BOOLEAN g_adds;

/* For the UI thread, which owns the volume list. */
static struct { host_disk_t *hd; BOOLEAN add; } g_ev[32];
static int             g_nev;
static pthread_mutex_t ev_mtx = PTHREAD_MUTEX_INITIALIZER;

static void ui_event(host_disk_t *hd, BOOLEAN add)
{
    pthread_mutex_lock(&ev_mtx);
    if (g_nev < (int)(sizeof g_ev / sizeof g_ev[0])) { g_ev[g_nev].hd = hd; g_ev[g_nev].add = add; g_nev++; }
    pthread_mutex_unlock(&ev_mtx);
}

void host_disk_hotplug_ui_tick(void)
{
    if (!__atomic_load_n(&g_nev, __ATOMIC_ACQUIRE)) return;
    BOOLEAN came = FALSE;
    pthread_mutex_lock(&ev_mtx);
    for (int i = 0; i < g_nev; i++) {
        host_disk_t *hd = g_ev[i].hd;
        if (g_ev[i].add) { if (hd->present) { (void)fs_volume_attach_disk(hd); came = TRUE; } continue; }
        const char *p = host_disk_blockdev_path(hd);
        if (p) pxh_disk_unmount_all(p);
        fs_volume_detach_disk(hd);
    }
    g_nev = 0;
    pthread_mutex_unlock(&ev_mtx);
    if (came) disk_media_retry_missing();
}

static unsigned long long sys_u64(const char *name, const char *attr)
{
    char p[320];
    unsigned long long v = 0;
    snprintf(p, sizeof p, "/sys/block/%s/%s", name, attr);
    FILE *f = fopen(p, "r");
    if (!f) return 0;
    if (fscanf(f, "%llu", &v) != 1) v = 0;
    fclose(f);
    return v;
}

static host_disk_t *registered(const char *dev)
{
    for (UINTN i = 0; i < host_disk_count(); i++) {
        host_disk_t *d = host_disk_get(i);
        const char *p = d && d->present && !d->is_guest_image ? host_disk_blockdev_path(d) : NULL;
        if (p && !strcmp(p, dev)) return d;
    }
    return NULL;
}

static void gone(known_t *k)
{
    if (k->hd && k->hd->present) {
        if (k->hd->is_host_disk) {                         /* what we run from: nothing sensible is left to do */
            serial_printf("[host-disk] ★%a went away — OS Adapter runs from it\n", k->name);
        } else {
            serial_printf("[host-disk] %a (%a) unplugged\n", k->hd->model, k->name);
            host_disk_remove(k->hd);
            ui_event(k->hd, FALSE);
            usb_ports_kick();
        }
    }
    memset(k, 0, sizeof *k);
}

/* §usb-auto — a USB disk the kernel finds in the computer's first moments was there when it was switched on. */
static void fill_live(host_disk_t *d, const char *path)
{
    struct timespec t = { 0 };
    d->auto_kept = d->auto_full = d->auto_new = d->auto_removed = d->auto_held = FALSE;
    host_disk_enum_fill(d, path);
    d->plugged_live = clock_gettime(CLOCK_BOOTTIME, &t) != 0 || t.tv_sec >= 20;
}

/* §usb-warm — what the volume list will ask of a new disk (fs/volume.c: libblkid, a few dozen reads all over it) is asked
 * here first, before anybody sees the disk: a USB 1.1 stick takes seconds over it, and the UI thread — the picture and the
 * mouse — would sit through that, while the guest's own first reads wait in the same line.  The answers stay in this
 * kernel's page cache for as long as somebody has the disk open: the caller closes the descriptor after the attach. */
static int warm(const char *dev)
{
    int fd = open(dev, O_RDONLY | O_CLOEXEC);
    UINT8 s[512], g[32 * 128];
    if (fd < 0) return -1;
    if (pxh_probe_id(dev, 0, NULL, 0, NULL, 0) == 0) return fd;             /* one file system on the whole disk */
    if (pread(fd, s, 512, 0) != 512 || s[510] != 0x55 || s[511] != 0xAA) return fd;
    for (int i = 0; i < 4; i++) {
        const UINT8 *e = s + 446 + i * 16;
        const UINT32 lba = (UINT32)e[8] | (UINT32)e[9] << 8 | (UINT32)e[10] << 16 | (UINT32)e[11] << 24;
        if (e[4] && e[4] != 0xEE && lba) (void)pxh_probe_id(dev, lba, NULL, 0, NULL, 0);
    }
    if (pread(fd, s, 512, 512) != 512 || memcmp(s, "EFI PART", 8)) return fd;
    if (pread(fd, g, sizeof g, 1024) != (ssize_t)sizeof g) return fd;       /* the usual place and entry size: a guess is enough */
    for (int i = 0; i < 32; i++) {
        unsigned long long lba;
        memcpy(&lba, g + i * 128 + 32, 8);
        if (lba) (void)pxh_probe_id(dev, lba, NULL, 0, NULL, 0);
    }
    return fd;
}

static void scan(BOOLEAN first)
{
    DIR *dir = opendir("/sys/block");
    if (!dir) return;
    for (int i = 0; i < KNOWN_MAX; i++) g_known[i].seen = FALSE;
    static struct { char name[32]; unsigned long long seq, sectors; } nw[KNOWN_MAX];
    int nn = 0;
    struct dirent *e;
    while ((e = readdir(dir))) {
        if (e->d_name[0] == '.' || strlen(e->d_name) >= sizeof nw[0].name || !host_disk_is_whole_name(e->d_name)) continue;
        unsigned long long seq = sys_u64(e->d_name, "diskseq"), sec = sys_u64(e->d_name, "size");
        known_t *k = NULL;
        for (int i = 0; i < KNOWN_MAX && !k; i++) if (g_known[i].used && !strcmp(g_known[i].name, e->d_name)) k = &g_known[i];
        if (k && k->seq == seq && k->sectors == sec) { k->seen = TRUE; continue; }
        if (nn < KNOWN_MAX) { snprintf(nw[nn].name, sizeof nw[nn].name, "%s", e->d_name); nw[nn].seq = seq; nw[nn].sectors = sec; nn++; }
    }
    closedir(dir);
    for (int i = 0; i < KNOWN_MAX; i++) if (g_known[i].used && !g_known[i].seen) gone(&g_known[i]);
    for (int j = 0; j < nn; j++) {
        known_t *k = NULL;
        for (int i = 0; i < KNOWN_MAX && !k; i++) if (!g_known[i].used) k = &g_known[i];
        if (!k) break;
        char dev[64];
        snprintf(dev, sizeof dev, "/dev/%.31s", nw[j].name);
        k->used = TRUE;
        snprintf(k->name, sizeof k->name, "%.31s", nw[j].name);
        k->seq = nw[j].seq; k->sectors = nw[j].sectors;
        k->hd = first ? registered(dev) : NULL;
        if (k->hd || !g_adds || !k->sectors) continue;
        const int fd = warm(dev);
        k->hd = host_disk_hot_add(dev, fill_live);
        if (!k->hd) { if (fd >= 0) close(fd); serial_printf("[host-disk] %a: cannot be opened\n", dev); continue; }
        serial_printf("[host-disk] %a (%a) plugged in — %d MB%a%a\n", k->hd->model, k->name,
                      (INT64)(k->hd->total_sectors / 2048), k->hd->is_usb ? " · USB" : "",
                      k->hd->is_host_disk ? " · OS Adapter's own" : "");
        ui_event(k->hd, TRUE);
        usb_ports_kick();
        if (fd >= 0) close(fd);                            /* the table's own descriptor keeps the cache from here */
    }
}

static void *hotplug_thread(void *arg)
{
    int s = (int)(intptr_t)arg;
    char buf[8192];
    scan(TRUE);
    for (;;) {
        struct pollfd p = { .fd = s, .events = POLLIN };
        int r = poll(&p, s >= 0 ? 1 : 0, s >= 0 ? -1 : 2000);
        if (r < 0) continue;
        BOOLEAN block = s < 0;
        /* a stick brings one message per partition, a pulled one the same: act once it is quiet */
        while (r > 0) {
            ssize_t n = recv(s, buf, sizeof buf, MSG_DONTWAIT);
            if (n > 0) { if (memmem(buf, (size_t)n, "SUBSYSTEM=block", 15)) block = TRUE; }
            else if (n < 0) {
                block = TRUE;                              /* ENOBUFS: something was missed — look */
                r = poll(&p, 1, 150);
            }
        }
        if (block) scan(FALSE);
    }
    return NULL;
}

void host_disk_hotplug_start(void)
{
    static BOOLEAN on;
    if (on) return;
    on = TRUE;
    g_adds = getenv("KVM_HOST_DISKS") == NULL;
    int s = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
    struct sockaddr_nl a = { .nl_family = AF_NETLINK, .nl_groups = 1 };
    if (s >= 0 && bind(s, (struct sockaddr *)&a, sizeof a)) { close(s); s = -1; }
    if (s < 0) serial_print("[host-disk] no uevent socket — looking at the disks every 2 s\n");
    pthread_t t;
    if (pthread_create(&t, NULL, hotplug_thread, (void *)(intptr_t)s)) { if (s >= 0) close(s); }
    else pthread_detach(t);
}
#endif
