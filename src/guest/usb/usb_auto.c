/*
 * «Host USB Device / (auto)» — §usb-auto (docs/device/DESIGN-P4-CLASS.md §3 U8 · 2026-12-26 · 12-27 user).
 *
 * Every USB device but keyboards and mice (those are the guest's as Keyboard / Mouse, or PS/2).  One that is not a disk is
 * hidden until the user gives it to the guest, and from then on what is remembered.  Of a disk
 * what decides is when this machine sees for the first time (2026-12-27 user; a stick and an external disk alike):
 *   it is there when the machine starts      hidden: stays with this computer, also when it comes back after a bad contact
 *   it is plugged in while the machine runs  shown: goes to the guest, now and whenever it is there
 * and from then on what is remembered, until the user says otherwise (Setup ▶ Main ▶ Host USB ▶
 * USB Device Defaults · the menu).
 *
 * What is remembered is the machine's (/USBDISKS.INI in its folder), so a restart — of the guest or of the computer —
 * changes nothing the user can see.  Never given: the disk we run from, a disk this computer is using at that moment
 * (mounted, or one of our own files is open on it: a CD image in a drive, a capture), a disk named in Setup, a stick
 * that is a floppy or a CD in the guest already.  «In use» is looked at when the disk would go in; a disk found in use
 * then stays until it is plugged in again or given in the menu — ejecting an image must not make its stick jump into
 * the guest before the next image can be picked.
 *
 * §multi-usb — several machines on one computer (bare metal; docs/host/DESIGN-MULTI-MACHINE.md §5.2):
 *   · the machine on the screen comes first; when it does not want the device, the one used last of those that do gets it at
 *     once, and the screen says so.  In front of the Manager nothing moves: a stick is wanted there.
 *   · only the machine on the screen decides about a device it has not met.  To the others it is one that was there already.
 *   · what a machine has stays with it when another one comes to the front.
 * Each machine writes what it wants into the table of the running ones (tell_tick) and reads the others' there (my_turn).
 */
#include "host/runreg.h"
#include "host/seat.h"
#include "guest/usb/usb_auto.h"
#include "guest/usb/usb_ports.h"
#include "guest/disk/disk_internal.h"
#include "guest/disk/topology.h"
#include "guest/usb/usb_host.h"
#include "guest/port/com.h"
#include "guest/port/com_pass.h"
#include "fs/meta.h"
#include "tools/serial.h"
#include "ui/ui_toast.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PORTS SETUP_USB_PORTS
#define PATHN "/USBDISKS.INI"

enum { GIVEN = 1, TAKEN, TOLD };                    /* TAKEN = the user hid it · TOLD = hidden because it was there at the start */
static const char *const word[] = { "", "given", "taken", "told" };

typedef struct { char id[120], name[48]; UINT8 state, port; } rec_t;      /* name: for the list while the disk is away */
static rec_t          *g_rec;                       /* oldest first; as many as there are */
static int             g_nrec, g_cap;
static BOOLEAN         g_dirty, g_loaded;
static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;

/* ---- what a disk is known by ---------------------------------------- */

static void id_of(const host_disk_t *hd, char out[120])
{
    if (hd->usb_id[0]) snprintf(out, 120, "usb:%s", hd->usb_id);
    else if (hd->is_gpt) {
        int n = snprintf(out, 120, "gpt:");
        for (int i = 0; i < 16; i++) n += snprintf(out + n, 120 - (size_t)n, "%02x", hd->gpt_disk_guid[i]);
    } else if (hd->mbr_disk_signature || hd->mbr_volser)
        snprintf(out, 120, "mbr:%08x:%08x", hd->mbr_disk_signature, hd->mbr_volser);
    else
        snprintf(out, 120, "size:%llu", (unsigned long long)hd->total_sectors);
}

static void load_locked(void);

static void rec_append(const rec_t *n)                /* g_mtx held */
{
    if (g_nrec == g_cap) {
        const int cap = g_cap ? g_cap * 2 : 32;
        rec_t *m = realloc(g_rec, (size_t)cap * sizeof *m);
        if (!m) return;
        g_rec = m;
        g_cap = cap;
    }
    g_rec[g_nrec++] = *n;
}

static rec_t *rec_find(const char *id)                /* g_mtx held */
{
    if (!g_loaded) load_locked();                     /* Setup before the guest starts · the floppy / CD auto-mount */
    for (int i = 0; i < g_nrec; i++) if (!strcmp(g_rec[i].id, id)) return &g_rec[i];
    return NULL;
}

static UINT8 state_of(const host_disk_t *hd, int *port)
{
    char id[120];
    id_of(hd, id);
    pthread_mutex_lock(&g_mtx);
    rec_t *r = rec_find(id);
    UINT8 s = r ? r->state : 0;
    if (port) *port = r ? r->port : 0;
    pthread_mutex_unlock(&g_mtx);
    return s;
}

static void remember_id(const char *id, const char *name, UINT8 state, int port)
{
    rec_t n = { .state = state, .port = (UINT8)port };
    snprintf(n.id, sizeof n.id, "%s", id);
    snprintf(n.name, sizeof n.name, "%s", name);
    pthread_mutex_lock(&g_mtx);
    rec_t *r = rec_find(n.id);
    if (!r || r->state != state || r->port != n.port || strcmp(r->name, n.name)) {
        if (r) { memmove(r, r + 1, (size_t)(g_rec + g_nrec - r - 1) * sizeof *r); g_nrec--; }
        rec_append(&n);
        g_dirty = TRUE;
    }
    pthread_mutex_unlock(&g_mtx);
}

static void remember(const host_disk_t *hd, UINT8 state, int port)
{
    char id[120], name[48];
    id_of(hd, id);
    usb_auto_name(hd, name, sizeof name);
    remember_id(id, name, state, port);
}

static void load_locked(void)
{
    char name[48] = "", *at = NULL, *buf = NULL;
    UINTN n = 0;
    g_loaded = TRUE;
    g_nrec = 0;
    for (UINTN cap = 16384; ; cap *= 2) {                 /* the whole file, however long */
        char *m = realloc(buf, cap);
        if (!m || EFI_ERROR(meta_read_file(PATHN, buf = m, cap - 1, &n))) { free(buf); return; }
        if (n < cap - 1) break;
    }
    buf[n] = 0;
    for (char *s = strtok_r(buf, "\r\n", &at); s; s = strtok_r(NULL, "\r\n", &at)) {
        char w[8];
        unsigned port;
        rec_t r = { 0 };
        if (sscanf(s, "%7s %u = %119[^\r\n]", w, &port, r.id) != 3 || port > PORTS) continue;
        if (!strcmp(w, "name")) { snprintf(name, sizeof name, "%.47s", r.id); continue; }       /* of the line below it */
        for (UINT8 k = GIVEN; k <= TOLD; k++) if (!strcmp(w, word[k])) r.state = k;
        r.port = (UINT8)port;
        memcpy(r.name, name, sizeof r.name);
        name[0] = 0;
        if (r.state) rec_append(&r);
    }
    free(buf);
}

static const usb_auto_at_t *g_at;                     /* usb_ports.c's: what each (auto) port has · [].dev changes under g_mtx */
static void devs_tick(void);
static void tell_tick(void);

void usb_auto_start(const usb_auto_at_t *at)
{
    g_at = at;
    pthread_mutex_lock(&g_mtx);
    if (!g_dirty) load_locked();
    pthread_mutex_unlock(&g_mtx);
}

void usb_auto_ui_tick(void)
{
    devs_tick();
    tell_tick();
    if (!__atomic_load_n(&g_dirty, __ATOMIC_RELAXED)) return;
    pthread_mutex_lock(&g_mtx);
    const size_t cap = 256 + (size_t)g_nrec * (sizeof(rec_t) + 32);
    char *buf = malloc(cap);
    if (!buf) { pthread_mutex_unlock(&g_mtx); return; }
    int n = snprintf(buf, cap, "; USB devices this machine has met (Setup > Main > Host USB) - <what> <port> = <device>\n");
    for (int i = 0; i < g_nrec; i++) {
        if (g_rec[i].name[0]) n += snprintf(buf + n, cap - (size_t)n, "name 0 = %s\n", g_rec[i].name);
        n += snprintf(buf + n, cap - (size_t)n, "%s %u = %s\n", word[g_rec[i].state], g_rec[i].port, g_rec[i].id);
    }
    g_dirty = FALSE;
    pthread_mutex_unlock(&g_mtx);
    if (EFI_ERROR(meta_write_file(PATHN, buf, (UINTN)n))) serial_print("[usb-auto] USBDISKS.INI could not be written\n");
    free(buf);
}

/* ---- names ----------------------------------------------------------- */

void usb_auto_name(const host_disk_t *hd, char *out, size_t cap)
{
    char m[48];
    const BOOLEAN has = hd->vendor[0] && strncmp(hd->model, hd->vendor, strlen(hd->vendor));
    snprintf(m, sizeof m, "%s%s%s", has ? hd->vendor : "", has ? " " : "", hd->model);
    for (size_t n = strlen(m); n && m[n - 1] == ' '; ) m[--n] = 0;
    const unsigned long long mb = hd->total_sectors * 512 / 1000000;
    if (mb >= 1000) snprintf(out, cap, "%.26s %llu GB", m, (mb + 500) / 1000);
    else            snprintf(out, cap, "%.26s %llu MB", m, mb);
}

/* A desktop's devices are the desktop's: there a port has what Setup names. */
static BOOLEAN autos_work(void)
{
#ifdef _WIN32
    return FALSE;
#else
    return !getenv("OSA_REMOTE");
#endif
}

static UINT64 key_of(const char *a, const char *b)
{
    UINT64 h = 0xCBF29CE484222325ull;
    for (; *a; a++) h = (h ^ (UINT8)*a) * 0x100000001B3ull;
    h = (h ^ '|') * 0x100000001B3ull;
    for (; *b; b++) h = (h ^ (UINT8)*b) * 0x100000001B3ull;
    return h ? h : 1;
}
static UINT64 disk_key(host_disk_t *hd)
{
    char id[120];
    const char *p = host_disk_blockdev_path(hd);
    id_of(hd, id);
    return key_of(p ? p : "", id);
}
static UINT64 dev_run_key(const usbdev_info_t *u) { return key_of(u->path, u->id); }
static UINT64 com_key(const char *path)           { return key_of("com", path); }
static int disk_turn(host_disk_t *hd, char *who, int cap)         { return seat_on() ? runreg_usb_turn(disk_key(hd), 0, who, cap) : RUN_TURN_YES; }
static int dev_turn(const usbdev_info_t *u, char *who, int cap)   { return seat_on() ? runreg_usb_turn(dev_run_key(u), u->serial ? com_key(u->path) : 0, who, cap) : RUN_TURN_YES; }

BOOLEAN usb_auto_said_in_front(const char *name)
{
    const char *m = getenv("OSA_MACHINE");
    char msg[160];
    if (seat_mine()) return FALSE;
    snprintf(msg, sizeof msg, "%.60s -> %.60s", name, m ? m : "another machine");
    runreg_tell(runreg_front(), msg, 0, 0);
    return TRUE;
}

/* ---- the rule --------------------------------------------------------- */

static BOOLEAN candidate(const host_disk_t *hd)
{
    return hd && hd->present && hd->is_usb && !hd->is_host_disk && !hd->is_guest_image && !hd->media_discard;
}

/* The port whose Source is that very device, or -1. */
static int port_names(const char *dev)
{
    const setup_cfg_t *c = setup_cfg_get();
    for (int p = 0; c && p < PORTS; p++)
        if (setup_usb_port_live(c, p) && c->usb_port[p] == SETUP_USB_DEVICE && c->usb_port_dev[p][0] && usbdev_same(c->usb_port_dev[p], dev)) return p;
    return -1;
}

static BOOLEAN named(const host_disk_t *hd)
{
    const topology_t *t = topology_get();
    for (UINTN i = 0; t && i < TOPO_MAX_HDD; i++)
        if (t->hdd[i].present && disk_slot_names(hd, &t->hdd[i])) return TRUE;
    return hd->usb_dev[0] && port_names(hd->usb_dev) >= 0;
}

enum { USE_NO = 0, USE_HERE, USE_MACHINE };
static int in_use(host_disk_t *hd, char *why, UINTN cap)
{
    char who[64];
    if (disk_turn(hd, who, sizeof who) == RUN_TURN_HELD) { snprintf(why, cap, "\"%s\" is using it", who); return USE_MACHINE; }
    if (host_disk_host_in_use(hd, why, cap)) return USE_HERE;
    if (!host_disk_files_open(hd)) {
        if (runreg_claim_disk(host_disk_blockdev_path(hd))) return USE_NO;      /* §multi */
        snprintf(why, cap, "another running machine has it");
        return USE_MACHINE;
    }
    snprintf(why, cap, "a file on it is open (an image in a drive?)");
    return USE_HERE;
}

/* ---- the devices that are no disk ------------------------------------- */

#define AWAY_MS 6000                                  /* more than usb_host.c's FOLLOW_MS: it may come back with its firmware in */
typedef struct {
    usbdev_info_t u;
    long long away;                                   /* pulled out then; 0 = here */
    int       port;                                   /* the guest port whose thread has it (usb_host.c) · -1 */
    BOOLEAN   removed, told;                          /* taken off the list while here · «no free port» was said */
} dev_t_;
static dev_t_  g_dev[32];                             /* g_mtx; written by the UI thread only (devs_read) */
static int     g_ndev;
static UINT32  g_dev_gen;

static long long now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000ll + t.tv_nsec / 1000000; }

static void dev_key(const char *dev, char out[120]) { snprintf(out, 120, "dev:%.*s", (int)strcspn(dev, " "), dev); }

static UINT8 dev_state(const char *dev, int *port)    /* g_mtx held */
{
    char id[120];
    dev_key(dev, id);
    const rec_t *r = rec_find(id);
    if (port) *port = r ? r->port : 0;
    return r ? r->state : 0;
}

/* Ours to give: not the disks (they have their own way in — one that is only a part of something stands for it), not the
 * keyboards and mice.  A CD/DVD drive only when the machine has no CD drive of its own to take the disc (§usb-place). */
static BOOLEAN general(const usbdev_info_t *u) { return !u->input && (!u->msc || (u->optical && !disk_has_cd_slot())); }

/* §usb-place · §com-auto — a serial adapter while a COM port is set to (auto), or one a COM port has by name: it goes there. */
static BOOLEAN to_com(const usbdev_info_t *u) { return u->serial && (com_pass_has_auto() || com_pass_of(u->path, NULL) >= 0); }

BOOLEAN usb_auto_com_may(const char *path)
{
    const BOOLEAN have = com_pass_of(path, NULL) >= 0;
    if (!usb_host_gen()) return have || seat_mine();  /* a machine without USB: nothing else in it wants it */
    BOOLEAN may = FALSE;
    pthread_mutex_lock(&g_mtx);
    for (int k = 0; k < g_ndev; k++) {                /* not met yet: a moment later */
        const dev_t_ *d = &g_dev[k];
        if (d->away || strcmp(d->u.path, path)) continue;
        may = d->port < 0 && port_names(d->u.id) < 0 && (d->removed || dev_state(d->u.id, NULL) == GIVEN)
           && (have || dev_turn(&d->u, NULL, 0) == RUN_TURN_YES);
    }
    pthread_mutex_unlock(&g_mtx);
    return may;
}

/* The computer was just switched on: what the kernel finds now was plugged in before (disk_hotplug.c fill_live). */
static BOOLEAN just_on(void)
{
#ifdef CLOCK_BOOTTIME
    struct timespec t;
    return clock_gettime(CLOCK_BOOTTIME, &t) == 0 && t.tv_sec < 20;
#else
    return FALSE;
#endif
}

/* §usb-list-async — the list is read by a thread of its own: the kernel holds a device's lock while it settles in, and
 * whoever reads that device's name in sysfs waits for it — seconds, with a slow or badly connected one. */
static pthread_mutex_t l_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  l_cv  = PTHREAD_COND_INITIALIZER;
static usbdev_info_t   l_v[48];
static int             l_n;
static BOOLEAN         l_want, l_have;                /* l_mtx */

static void *list_thread(void *arg)
{
    static usbdev_info_t v[48];
    pthread_mutex_lock(&l_mtx);
    for (;;) {
        while (!l_want) pthread_cond_wait(&l_cv, &l_mtx);
        l_want = FALSE;
        pthread_mutex_unlock(&l_mtx);
        const int n = usbdev_list(v, 48);
        pthread_mutex_lock(&l_mtx);
        memcpy(l_v, v, sizeof l_v);
        l_n = n;
        __atomic_store_n(&l_have, TRUE, __ATOMIC_RELEASE);
        pthread_cond_broadcast(&l_cv);
    }
    return arg;
}

static void list_ask(void)
{
    static BOOLEAN up;
    pthread_t t;
    if (!up) { if (pthread_create(&t, NULL, list_thread, NULL)) return; pthread_detach(t); up = TRUE; }
    pthread_mutex_lock(&l_mtx);
    l_want = TRUE;
    pthread_cond_broadcast(&l_cv);
    pthread_mutex_unlock(&l_mtx);
}

static void devs_read(BOOLEAN say)                    /* UI thread: takes in the list the thread has read, if there is one */
{
    static usbdev_info_t v[48];
    static BOOLEAN first = TRUE;
    if (!__atomic_load_n(&l_have, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&l_mtx);
    const int n = l_n;
    memcpy(v, l_v, sizeof v);
    l_have = FALSE;
    pthread_mutex_unlock(&l_mtx);
    const BOOLEAN live = !first && say && !just_on();
    BOOLEAN have[48] = { FALSE }, change = first;
    int port[48];
    char msg[160] = "";
    first = FALSE;
    for (int i = 0; i < n; i++) port[i] = usb_host_port_of(&v[i]);
    pthread_mutex_lock(&g_mtx);
    for (int k = 0; k < g_ndev; k++) {
        dev_t_ *d = &g_dev[k];
        int at = -1;
        for (int i = 0; i < n && at < 0; i++) if (!have[i] && !strcmp(v[i].id, d->u.id) && (d->away || !strcmp(v[i].path, d->u.path))) at = i;
        if (at < 0) { if (!d->away) { d->away = now_ms(); change = TRUE; } d->port = -1; continue; }
        have[at] = TRUE;
        if (d->away) { d->away = 0; d->removed = d->told = FALSE; change = TRUE; }
        d->u = v[at];
        d->port = port[at];
    }
    for (int i = 0; i < n && g_ndev < 32; i++) {
        if (have[i] || (!general(&v[i]) && port[i] < 0)) continue;
        g_dev[g_ndev++] = (dev_t_){ .u = v[i], .port = port[i] };
        change = TRUE;
    }
    for (int k = 0; k < g_ndev; k++) {
        const dev_t_ d = g_dev[k];
        if (d.away || d.removed || !general(&d.u)) continue;
        const char *as = d.port >= 0 && g_at ? g_at[d.port].dev : "";
        if (d.port >= 0 && !as[0]) continue;                               /* Setup put it there */
        const BOOLEAN com = to_com(&d.u);
        const UINT8 was = dev_state(d.u.id, NULL);
        if (was && !(com && was == TOLD)) continue;                         /* TOLD = nobody decided: it has a place now */
        if (!seat_mine() && !as[0]) continue;                               /* §multi-usb: the machine on the screen decides */
        const BOOLEAN held = dev_turn(&d.u, NULL, 0) == RUN_TURN_HELD;
        char id[120];
        dev_key(d.u.id, id);
        const UINT8 st = as[0] || (com && !held) ? GIVEN : TOLD;                          /* given: the same thing as another product, firmware in */
        if (st == was) continue;
        change = TRUE;
        pthread_mutex_unlock(&g_mtx);
        remember_id(id, d.u.name, st, d.port + 1);
        pthread_mutex_lock(&g_mtx);
        if (st == TOLD && live && !held) snprintf(msg, sizeof msg, "%s stays with this PC (Ctrl+Alt+Pause > Media & USB)", d.u.name);
    }
    pthread_mutex_unlock(&g_mtx);
    if (msg[0]) {
        BOOLEAN any = FALSE;
        for (int p = 0; p < PORTS; p++) any |= usb_ports_auto_state(p) >= 0;
        serial_printf("[usb-auto] %a\n", msg);
        if (any) ui_toast_show(msg);
    }
    if (change) usb_ports_kick();
}

static void devs_tick(void)
{
    const UINT32 gen = usb_host_gen();
    if (gen != g_dev_gen) { g_dev_gen = gen; if (autos_work()) list_ask(); }
    devs_read(TRUE);
    BOOLEAN change = FALSE;
    for (int k = 0; k < g_ndev; k++) {
        if (!g_dev[k].away || now_ms() - g_dev[k].away < AWAY_MS) continue;
        pthread_mutex_lock(&g_mtx);
        memmove(&g_dev[k], &g_dev[k + 1], (size_t)(--g_ndev - k) * sizeof g_dev[0]);
        pthread_mutex_unlock(&g_mtx);
        k--;
        change = TRUE;
    }
    if (change) usb_ports_kick();
}

/* A free (auto) port for it (NULL = a disk), or -1 with the reason. */
static int free_port(const usbdev_info_t *u, const char **why)
{
    const char *no = "Set a USB port to Host USB Device, (auto) in Setup > Devices > USB";
    for (int p = 0; p < PORTS; p++) {
        const int st = usb_ports_auto_state(p);
        if (st < 0) continue;
        const char *r = !st ? "Every USB port set to (auto) is taken" : u ? usbdev_refuse(u, p >= 4) : NULL;
        if (!r) return p;
        no = r;
    }
    if (why) *why = no;
    return -1;
}

void usb_auto_drop(usb_auto_at_t at[PORTS], const BOOLEAN is_auto[PORTS])
{
    for (int p = 0; p < PORTS; p++) {
        host_disk_t *hd = at[p].hd;
        if (hd && (!is_auto[p] || !candidate(hd) || named(hd) || (state_of(hd, NULL) != GIVEN && !hd->auto_removed))) at[p].hd = NULL;
        if (!at[p].dev[0]) continue;
        const BOOLEAN on = usb_host_ready(p);
        pthread_mutex_lock(&g_mtx);
        BOOLEAN here = FALSE, removed = FALSE, com = FALSE;
        for (int k = 0; k < g_ndev; k++) if (usbdev_same(g_dev[k].u.id, at[p].dev)) { here = TRUE; removed |= g_dev[k].removed; com |= to_com(&g_dev[k].u); }
        if (!is_auto[p] || (!here && !on) || com || port_names(at[p].dev) >= 0 || (dev_state(at[p].dev, NULL) != GIVEN && !removed)) at[p].dev[0] = 0;
        pthread_mutex_unlock(&g_mtx);
    }
}

static void devs_assign(usb_auto_at_t at[PORTS], const BOOLEAN is_auto[PORTS])
{
    static dev_t_ v[32];
    pthread_mutex_lock(&g_mtx);
    const int n = g_ndev;
    memcpy(v, g_dev, sizeof v);
    pthread_mutex_unlock(&g_mtx);
    for (int i = 0; i < n; i++) {
        const usbdev_info_t *u = &v[i].u;
        if (v[i].away || v[i].port >= 0 || !general(u) || port_names(u->id) >= 0) continue;
        int was = 0, port = -1;
        BOOLEAN has = FALSE;
        pthread_mutex_lock(&g_mtx);
        const UINT8 st = dev_state(u->id, &was);
        pthread_mutex_unlock(&g_mtx);
        if (st != GIVEN) continue;
        for (int p = 0; p < PORTS; p++) has |= at[p].dev[0] && usbdev_same(at[p].dev, u->id);
        if (has) continue;
        const BOOLEAN com = to_com(u);
        char who[64];
        const int turn = com && com_pass_of(u->path, NULL) >= 0 ? RUN_TURN_YES : dev_turn(u, who, sizeof who);
        if (turn == RUN_TURN_WAIT || (turn == RUN_TURN_HELD && (v[i].told || !seat_mine()))) continue;
        if (com && (com_pass_of(u->path, NULL) >= 0 || com_pass_auto_free())) continue;
        const char *no = com ? "no free COM port set to (auto)" : "no free USB port set to (auto)";
        char held[96];
        if (turn == RUN_TURN_HELD) { snprintf(held, sizeof held, "\"%s\" is using it", who); no = held; }
        for (int k = was ? -1 : 0; k < PORTS && port < 0 && !com && turn == RUN_TURN_YES; k++) {            /* first the port it had the last time */
            const int p = k < 0 ? was - 1 : k;
            if (!is_auto[p] || at[p].hd || at[p].dev[0]) continue;
            const char *r = usbdev_refuse(u, p >= 4);
            if (r) no = r; else port = p;
        }
        if (port < 0) {
            if (v[i].told) continue;
            pthread_mutex_lock(&g_mtx);
            for (int k = 0; k < g_ndev; k++) if (!strcmp(g_dev[k].u.id, u->id)) g_dev[k].told = TRUE;
            pthread_mutex_unlock(&g_mtx);
            char msg[160];
            snprintf(msg, sizeof msg, "%s: %s", u->name, no);
            serial_printf("[usb-auto] %a\n", msg);
            if (seat_mine()) ui_toast_show(msg);
            continue;
        }
        pthread_mutex_lock(&g_mtx);
        snprintf(at[port].dev, sizeof at[port].dev, "%s", u->id);
        pthread_mutex_unlock(&g_mtx);
        char id[120];
        dev_key(u->id, id);
        remember_id(id, u->name, GIVEN, port + 1);
        serial_printf("[usb-auto] %a -> port %d\n", u->name, (INT64)(port + 1));      /* usb_ports.c says it once it is in */
    }
}

static void meet(BOOLEAN list)                        /* list = for «USB Device Defaults»: the ones another machine has, too */
{
    if (!autos_work()) return;
    for (UINTN i = 0; i < host_disk_count(); i++) {
        host_disk_t *hd = host_disk_get(i);
        if (!candidate(hd) || hd->auto_removed || state_of(hd, NULL)) continue;      /* removed from the list: new when it is next plugged in */
        if (!seat_mine()) { hd->plugged_live = FALSE; continue; }                    /* §multi-usb: here already when we come to the front */
        const BOOLEAN held = disk_turn(hd, NULL, 0) == RUN_TURN_HELD;
        if (held) hd->plugged_live = FALSE;
        if (held && !list) continue;
        remember(hd, hd->plugged_live ? GIVEN : TOLD, 0);
        hd->auto_new = !hd->plugged_live && !held;
    }
}
void usb_auto_meet(void) { meet(FALSE); }

/* §multi-usb — UI thread, every tick: what this machine wants of each device, for the others; and a look at the ports again when one
 * of them, or who has the screen, changed. */
static void tell_tick(void)
{
    static UINT32 seen;
    static BOOLEAN mine;
    static long long last;
    run_usb_t v[RUN_USB_MAX];
    int n = 0, autos = 0;
    const int up = usb_ports_up();
    if (!up || !seat_on() || !autos_work()) return;
    const UINT32 gen = runreg_usb_gen();
    if (gen == seen && now_ms() - last < 250) return;
    if (gen != seen) usb_ports_again();
    if (seat_mine() && !mine && usb_host_gen()) list_ask();         /* the ones nobody has decided about are ours to decide */
    mine = seat_mine();
    seen = gen;
    last = now_ms();
    for (int p = 0; p < PORTS; p++) autos += usb_ports_auto_state(p) >= 0;
    for (UINTN i = 0; i < host_disk_count() && n < RUN_USB_MAX; i++) {
        host_disk_t *hd = host_disk_get(i);
        if (!candidate(hd)) continue;
        const UINT8 st = state_of(hd, NULL);
        UINT32 say = RUN_USB_NO;
        if (disk_host_guest_bound(hd, NULL, NULL) || usb_ports_auto_has(hd)) say = RUN_USB_HAS;
        else if (host_disk_files_open(hd))                                   say = RUN_USB_KEEP;
        else if (up == 2 && (named(hd) || (st == GIVEN && autos)))           say = RUN_USB_WANT;
        else if (up == 2 && !st && mine && !hd->auto_removed && disk_turn(hd, NULL, 0) != RUN_TURN_HELD) continue;     /* not met yet: they wait */
        v[n++] = (run_usb_t){ disk_key(hd), say };
    }
    pthread_mutex_lock(&g_mtx);
    for (int k = 0; k < g_ndev && n < RUN_USB_MAX; k++) {
        const dev_t_ *d = &g_dev[k];
        if (d->away) continue;
        const UINT8 st = dev_state(d->u.id, NULL);
        const BOOLEAN com = to_com(&d->u);
        UINT32 say = RUN_USB_NO;
        if (d->port >= 0 || com_pass_of(d->u.path, NULL) >= 0)                              say = RUN_USB_HAS;
        else if (!general(&d->u) || port_names(d->u.id) >= 0 || (st == GIVEN && (autos || com))) say = RUN_USB_WANT;
        else if (!st && mine && !d->removed && dev_turn(&d->u, NULL, 0) != RUN_TURN_HELD)   continue;
        v[n++] = (run_usb_t){ dev_run_key(&d->u), say };
    }
    pthread_mutex_unlock(&g_mtx);
    char path[COM_PORT_MAX][USBDEV_ID_LEN];
    const int nc = com_pass_paths(path);
    for (int i = 0; i < nc && n < RUN_USB_MAX; i++) v[n++] = (run_usb_t){ com_key(path[i]), RUN_USB_HAS };
    runreg_usb_say(up == 2 ? RUN_USB_LISTS : com_pass_has_auto() ? RUN_USB_COM : RUN_USB_UP, v, n);
}

void usb_auto_assign(usb_auto_at_t at[PORTS], const BOOLEAN is_auto[PORTS], BOOLEAN quiet)
{
    BOOLEAN any = FALSE;
    for (int p = 0; p < PORTS; p++) any |= is_auto[p];
    if (!any || !autos_work()) return;
    for (UINTN i = 0; seat_on() && i < host_disk_count(); i++) {    /* §multi — what this machine no longer has is free for the others */
        const char *path = host_disk_blockdev_path(host_disk_get(i));
        BOOLEAN has = !path;                                        /* by the name: one that was pulled out may have left it to the next */
        for (UINTN k = 0; k < host_disk_count() && !has; k++) {
            host_disk_t *hd = host_disk_get(k);
            const char *q = hd ? host_disk_blockdev_path(hd) : NULL;
            if (!q || strcmp(q, path)) continue;
            has = hd->is_guest_image || disk_host_guest_bound(hd, NULL, NULL) || (hd->present && named(hd));
            for (int p = 0; p < PORTS; p++) has |= at[p].hd == hd;
        }
        if (!has) runreg_drop_disk(path);
    }
    char msg[160], name[48], why[160];
    for (UINTN i = 0; i < host_disk_count(); i++) {
        host_disk_t *hd = host_disk_get(i);
        if (!candidate(hd) || hd->auto_kept || disk_host_guest_bound(hd, NULL, NULL) || named(hd)) continue;
        int port = -1, was = 0;
        for (int p = 0; p < PORTS; p++) if (at[p].hd == hd) port = p;
        if (port >= 0) continue;
        const UINT8 st = state_of(hd, &was);
        usb_auto_name(hd, name, sizeof name);
        if (st != GIVEN) {
            if (!hd->auto_new) continue;                            /* said once, when it is first seen */
            hd->auto_new = FALSE;
            snprintf(msg, sizeof msg, "%s stays with this PC (Ctrl+Alt+Pause > Media & USB)", name);
            serial_printf("[usb-auto] %a\n", msg);
            ui_toast_show(msg);
            continue;
        }
        const int turn = disk_turn(hd, NULL, 0);
        if (turn == RUN_TURN_WAIT) continue;                        /* §multi-usb */
        const int use = in_use(hd, why, sizeof why);
        if (use == USE_MACHINE) {                                   /* ours when that one lets go of it */
            if (turn == RUN_TURN_HELD && seat_mine() && !hd->auto_held) {
                hd->auto_held = TRUE;
                snprintf(msg, sizeof msg, "%s: %.100s", name, why);
                serial_printf("[usb-auto] %a\n", msg);
                ui_toast_show(msg);
            }
            continue;
        }
        if (use) {
            hd->auto_kept = TRUE;
            serial_printf("[usb-auto] %a stays with this computer: %a\n", name, why);
            if (seat_mine() && (!quiet || hd->plugged_live)) { snprintf(msg, sizeof msg, "%s stays with this PC: in use here", name); ui_toast_show(msg); }
            continue;
        }
        if (was && is_auto[was - 1] && !at[was - 1].hd && !at[was - 1].dev[0]) port = was - 1;       /* the port it had the last time */
        for (int p = 0; p < PORTS && port < 0; p++) if (is_auto[p] && !at[p].hd && !at[p].dev[0]) port = p;
        if (port < 0) {
            if (hd->auto_full) continue;
            hd->auto_full = TRUE;
            snprintf(msg, sizeof msg, "%s: no free USB port set to (auto)", name);
            serial_printf("[usb-auto] %a\n", msg);
            if (seat_mine()) ui_toast_show(msg);
            continue;
        }
        hd->auto_full = hd->auto_held = FALSE;
        at[port].hd = hd;
        remember(hd, GIVEN, port + 1);
        char where[24];
        usb_port_label(port, where, sizeof where);
        snprintf(msg, sizeof msg, "%s -> guest, %s%s", name, where,
                 hd->exfat ? " (exFAT: not for Windows before XP)" :
                 hd->is_gpt ? " (GPT: not for Windows before Vista)" : "");
        serial_printf("[usb-auto] %a\n", msg);
        if ((!quiet || hd->plugged_live) && !usb_auto_said_in_front(name)) ui_toast_show(msg);
    }
    devs_assign(at, is_auto);
}

void usb_auto_keep(host_disk_t *hd) { hd->auto_kept = TRUE; }

/* ---- the menu ---------------------------------------------------------- */

static BOOLEAN dev_row(const dev_t_ *d, usb_auto_row_t *r)
{
    if (d->away || (!general(&d->u) && d->port < 0)) return FALSE;
    memset(r, 0, sizeof *r);
    const int name = port_names(d->u.id);
    int port = d->port;
    for (int p = 0; g_at && p < PORTS && port < 0; p++) if (g_at[p].dev[0] && usbdev_same(g_at[p].dev, d->u.id)) port = p;
    const char *as = port >= 0 && g_at && g_at[port].dev[0] ? g_at[port].dev : d->u.id;      /* the product it was given as */
    dev_key(as, r->id);
    snprintf(r->name, sizeof r->name, "%s", d->u.name);
    r->in_guest = port >= 0;
    r->fixed    = name >= 0 || (port >= 0 && (!g_at || !g_at[port].dev[0]));
    if (port >= 0) { usb_port_label(port, r->where, sizeof r->where); return TRUE; }
    BOOLEAN by_name = FALSE;
    const int c = com_pass_of(d->u.path, &by_name);
    if (c < 0) return TRUE;
    r->in_guest = TRUE;
    r->fixed   |= by_name;
    snprintf(r->where, sizeof r->where, "COM%d", c + 1);
    return TRUE;
}

int usb_auto_list(usb_auto_row_t *rows, int max)
{
    int n = 0;
    if (autos_work()) {                                               /* what is there now — but the menu does not wait for a slow one */
        struct timespec t;
        devs_read(TRUE);
        list_ask();
        clock_gettime(CLOCK_REALTIME, &t);
        if ((t.tv_nsec += 150000000) >= 1000000000) { t.tv_sec++; t.tv_nsec -= 1000000000; }
        pthread_mutex_lock(&l_mtx);
        while (!l_have && pthread_cond_timedwait(&l_cv, &l_mtx, &t) == 0) { }
        pthread_mutex_unlock(&l_mtx);
        devs_read(FALSE);
    }
    for (int pass = 0; pass < 2; pass++)                              /* the guest's first */
        for (UINTN i = 0; i < host_disk_count() && n < max; i++) {
            host_disk_t *hd = host_disk_get(i);
            if (!candidate(hd)) continue;
            UINT8 kind = 0, pos = 0xFF;
            const BOOLEAN ours = usb_ports_auto_has(hd), bound = disk_host_guest_bound(hd, &kind, &pos);
            if ((ours || bound) != (pass == 0)) continue;
            usb_auto_row_t *r = &rows[n++];
            memset(r, 0, sizeof *r);
            id_of(hd, r->id);
            r->in_guest = ours || bound;
            r->fixed = (bound && !ours) || (!bound && !ours && named(hd));
            usb_auto_name(hd, r->name, sizeof r->name);
            if (bound && kind == 'H' && TOPO_POS_IS_USB(pos)) usb_port_label(TOPO_POS_USB_INDEX(pos), r->where, sizeof r->where);
            else if (bound) snprintf(r->where, sizeof r->where, "%s", kind == 'C' ? "CD-ROM" : kind == 'F' ? "Floppy" : "Hard Disk");
        }
    for (int pass = 0; pass < 2; pass++)
        for (int k = 0; k < g_ndev && n < max; k++) {
            usb_auto_row_t r;
            if (dev_row(&g_dev[k], &r) && r.in_guest == (pass == 0)) rows[n++] = r;
        }
    return n;
}

static host_disk_t *here(const char *want);
static dev_t_ *dev_here(const char *id)
{
    char k[120];
    for (int i = 0; i < g_ndev; i++) { dev_key(g_dev[i].u.id, k); if (!g_dev[i].away && !strcmp(k, id)) return &g_dev[i]; }
    return NULL;
}

const char *usb_auto_toggle(const usb_auto_row_t *want)
{
    static char msg[160];
    static usb_auto_row_t rows[USB_AUTO_ROWS];
    char name[48], why[160];
    const usb_auto_row_t *r = NULL;
    const char *no = NULL;
    const int n = usb_auto_list(rows, USB_AUTO_ROWS);
    for (int i = 0; i < n && !r; i++) if (!strcmp(rows[i].id, want->id)) r = &rows[i];
    if (!r) return "That device is not here any more";
    if (r->fixed) return "This device is set in Setup > Devices";
    int was = 0;
    if (!strncmp(r->id, "dev:", 4)) {
        pthread_mutex_lock(&g_mtx);
        const rec_t *rec = rec_find(r->id);
        if (rec) was = rec->port;
        pthread_mutex_unlock(&g_mtx);
        dev_t_ *d = dev_here(r->id);
        if (r->in_guest) {
            if (d) d->removed = FALSE;
            remember_id(r->id, r->name, TAKEN, was);
            usb_ports_kick();
            snprintf(msg, sizeof msg, "%s is back with this PC", r->name);
            return msg;
        }
        if (!d) return "That device is not here any more";
        if (dev_turn(&d->u, why, sizeof why) == RUN_TURN_HELD) { snprintf(msg, sizeof msg, "%s: \"%.60s\" is using it", r->name, why); return msg; }
        const BOOLEAN com = to_com(&d->u);
        if (com && !com_pass_auto_free()) { snprintf(msg, sizeof msg, "%s: every COM port set to (auto) is taken", r->name); return msg; }
        if (!com && free_port(&d->u, &no) < 0) { snprintf(msg, sizeof msg, "%s: %s", r->name, no); return msg; }
        d->removed = d->told = FALSE;
        remember_id(r->id, r->name, GIVEN, was);
        usb_ports_kick();
        return NULL;
    }
    host_disk_t *hd = here(r->id);
    if (!hd) return "That device is not here any more";
    usb_auto_name(hd, name, sizeof name);
    (void)state_of(hd, &was);
    if (r->in_guest) {
        hd->auto_removed = FALSE;
        remember(hd, TAKEN, was);
        usb_ports_kick();
        snprintf(msg, sizeof msg, "%s is back with this PC", name);
        return msg;
    }
    if (free_port(NULL, &no) < 0) return no;
    if (in_use(hd, why, sizeof why)) { snprintf(msg, sizeof msg, "%s: %.60s", name, why); return msg; }
    hd->auto_kept = hd->auto_full = hd->auto_removed = FALSE;
    remember(hd, GIVEN, was);
    usb_ports_kick();
    return NULL;                                          /* the port says where it went */
}

/* ---- «USB Device Defaults» (§usb-list · ui/ui_usbdisks.c) ------------------ */

BOOLEAN usb_auto_hidden(const host_disk_t *hd) { return state_of(hd, NULL) == TAKEN || (hd->usb_dev[0] && port_names(hd->usb_dev) >= 0); }

static host_disk_t *here(const char *want)
{
    char id[120];
    for (UINTN i = 0; i < host_disk_count(); i++) {
        host_disk_t *hd = host_disk_get(i);
        if (!candidate(hd)) continue;
        id_of(hd, id);
        if (!strcmp(id, want)) return hd;
    }
    return NULL;
}

int usb_auto_records(const usb_auto_dev_t **out, BOOLEAN meet_new)
{
    static usb_auto_dev_t *d;
    static int cap;
    static usb_auto_row_t rows[USB_AUTO_ROWS];
    int n = 0;
    if (meet_new) meet(TRUE);
    const int nr = usb_auto_list(rows, USB_AUTO_ROWS);
    pthread_mutex_lock(&g_mtx);
    if (!g_loaded) load_locked();
    if (g_nrec > cap) {
        usb_auto_dev_t *m = realloc(d, (size_t)g_nrec * sizeof *m);
        if (m) { d = m; cap = g_nrec; }
    }
    for (int pass = 0; pass < 2; pass++)                            /* plugged in first; then the one met last first */
        for (int i = g_nrec - 1; i >= 0 && n < cap; i--) {
            const rec_t *r = &g_rec[i];
            const BOOLEAN dev = !strncmp(r->id, "dev:", 4);
            const host_disk_t *hd = dev ? NULL : here(r->id);
            const usb_auto_row_t *row = NULL;
            for (int k = 0; k < nr && !row; k++) if (!strcmp(rows[k].id, r->id)) row = &rows[k];
            if ((hd || (dev && row)) == (pass != 0)) continue;
            usb_auto_dev_t *e = &d[n++];
            memset(e, 0, sizeof *e);
            e->here = pass == 0;
            memcpy(e->id, r->id, sizeof e->id);
            unsigned v, p;
            if (r->name[0]) memcpy(e->name, r->name, sizeof e->name);
            else if (sscanf(r->id, "usb:%4x:%4x", &v, &p) == 2) snprintf(e->name, sizeof e->name, "USB device %04x:%04x", v, p);
            else snprintf(e->name, sizeof e->name, "USB device");   /* (a file from before the names) */
            e->shown = r->state == GIVEN;
            if (!row) continue;
            memcpy(e->where, row->where, sizeof e->where);
            e->in_guest = row->in_guest;
            e->named    = hd ? named(hd) : row->fixed;
            /* auto-mounted as a floppy / CD at the start: the guest has it, unless the user hides it */
            if (hd && r->state == TOLD && e->in_guest) e->shown = TRUE;
        }
    pthread_mutex_unlock(&g_mtx);
    *out = d;
    return n;
}

const char *usb_auto_set_default(const usb_auto_dev_t *d, BOOLEAN shown)
{
    static char msg[160];
    char why[160];
    const BOOLEAN dev = !strncmp(d->id, "dev:", 4);
    const char *no = NULL;
    host_disk_t *hd = dev ? NULL : here(d->id);                     /* by what it is: it may have come or gone since */
    pthread_mutex_lock(&g_mtx);
    rec_t *r = rec_find(d->id);
    if (r) { r->state = shown ? GIVEN : TAKEN; g_dirty = TRUE; }    /* in place: the list keeps its order */
    pthread_mutex_unlock(&g_mtx);
    usb_auto_ui_tick();                                             /* now: Setup may be there without the guest */
    if (dev && r) {
        dev_t_ *u = dev_here(d->id);
        if (u) u->removed = u->told = FALSE;
        usb_ports_kick();
        if (!u || !shown || to_com(&u->u) || d->in_guest || d->named || !usb_ports_any() || free_port(&u->u, &no) >= 0) return NULL;
        snprintf(msg, sizeof msg, "%s: %s", d->name, no);
        return msg;
    }
    if (!hd || !r) return NULL;
    if (shown) hd->auto_kept = hd->auto_full = FALSE;
    usb_ports_kick();
    if (!shown && disk_host_guest_bound(hd, NULL, NULL) && !usb_ports_auto_has(hd))
        return "It is in a drive of the guest: hidden after the next reset";
    if (!shown || !usb_ports_any() || usb_ports_auto_has(hd) || disk_host_guest_bound(hd, NULL, NULL)) return NULL;
    if (free_port(NULL, &no) < 0) return no;
    if (in_use(hd, why, sizeof why)) { snprintf(msg, sizeof msg, "%s: %.60s", d->name, why); return msg; }
    return NULL;
}

void usb_auto_remove(const usb_auto_dev_t *d)
{
    host_disk_t *hd = here(d->id);
    dev_t_ *u = dev_here(d->id);
    if (u) u->removed = TRUE;
    if (hd) hd->auto_removed = TRUE;                                /* before the record goes: the guest keeps what it has */
    pthread_mutex_lock(&g_mtx);
    rec_t *r = rec_find(d->id);
    if (r) { memmove(r, r + 1, (size_t)(g_rec + g_nrec - r - 1) * sizeof *r); g_nrec--; g_dirty = TRUE; }
    pthread_mutex_unlock(&g_mtx);
    usb_auto_ui_tick();
}
