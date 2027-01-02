/* host/runreg.c — §multi: the table of running machines (runreg.h). */
#include "host/runreg.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RUN_SLOTS 32
#define RUN_MAGIC 0x364E5552u                        /* "RUN6" — the layout below */
typedef struct {
    uint32_t pid;                                    /* 0 = never used */
    uint32_t left;                                   /* turned off on purpose */
    uint64_t start;                                  /* the process's start time: a reused pid is not it */
    uint32_t resetting, req, mac_set;
    int32_t  core, wheel;
    uint8_t  mac[8];
    uint32_t manager;                                /* not a machine: the Manager */
    char     dir[512];
    char     disks[1024];                            /* KVM_HOST_DISKS: the passthrough disks it was given · bare metal: the ones it took */
    uint32_t mru, button, thumb_gen, say_gen, say_seen, say_bad, say_open, load;     /* bare metal (stage 2) · load = runreg_set_load */
    char     say[240];
    char     setup[512];                             /* the Manager: the machine whose Setup it has open */
    uint32_t busy;                                   /* the Manager writes something */
    uint32_t knows;                                  /* runreg_knows_button */
    uint32_t usb_up, usb_n;                          /* §multi-usb: RUN_USB_UP … (0 = still starting) */
    run_usb_t usb[RUN_USB_MAX];
} run_slot_t;
typedef struct {
    uint32_t magic, size;
    uint32_t front, lit, mru, off_stage, vol, usb_gen;        /* vol: 0 = not set · else 0x10000 | muted << 8 | percent */
    uint64_t off_t0, peek;
    uint32_t prefs, focus;                           /* focus: a desktop's front machine (its pid) */
    run_slot_t s[RUN_SLOTS];
} run_table_t;

static run_table_t *g_t;
static run_slot_t  *g_me;
static int          g_tried;

/* the system's part: the shared memory (zeroed when new) · this process · «when did pid start» (0 = there is none) */
void     *runreg_plat_map(size_t size);
uint32_t  runreg_plat_pid(void);
uint64_t  runreg_plat_start(uint32_t pid);
uint32_t  runreg_plat_replaces(void);                /* the process this one takes the place of (Windows' execv) · 0 */

#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
void *runreg_plat_map(size_t size)
{
    char d[300], p[340];
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (getenv("OSA_APPLIANCE")) snprintf(d, sizeof d, "/run/os-adapter");
    else if (rt && *rt) snprintf(d, sizeof d, "%s/os-adapter", rt);
    else           snprintf(d, sizeof d, "/run/user/%u/os-adapter", (unsigned)getuid());
    mkdir(d, 0700);
    snprintf(p, sizeof p, "%s/running", d);
    int fd = open(p, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return NULL;
    void *m = ftruncate(fd, (off_t)size) == 0 ? mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    close(fd);
    return m == MAP_FAILED ? NULL : m;
}
/* The small pictures of the programs (bare metal only): pages exist once written. */
static uint32_t *thumbs(void)
{
    static uint32_t *m; static int tried;
    if (tried) return m;
    tried = 1;
    const size_t size = (size_t)RUN_SLOTS * RUN_THUMB_W * RUN_THUMB_H * 4;
    int fd = getenv("OSA_APPLIANCE") ? open("/run/os-adapter/thumbs", O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600) : -1;
    if (fd < 0) return NULL;
    void *p = ftruncate(fd, (off_t)size) == 0 ? mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    close(fd);
    return m = p == MAP_FAILED ? NULL : p;
}
uint32_t runreg_plat_pid(void) { return (uint32_t)getpid(); }
uint32_t runreg_plat_replaces(void) { return 0; }
uint64_t runreg_plat_start(uint32_t pid)
{
    char p[64], b[1024];
    snprintf(p, sizeof p, "/proc/%u/stat", pid);
    FILE *f = fopen(p, "r");
    if (!f) return 0;
    size_t n = fread(b, 1, sizeof b - 1, f);
    fclose(f);
    b[n] = 0;
    char *c = strrchr(b, ')');                       /* the name may hold blanks and brackets */
    char st = 0;
    unsigned long long t = 0;
    if (!c || sscanf(c + 1, " %c %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %llu", &st, &t) != 2) return 0;
    return st == 'Z' || st == 'X' ? 0 : t;           /* a zombie has ended */
}
#else
static uint32_t *thumbs(void) { return NULL; }
#endif

static run_table_t *table(void)
{
    if (!g_tried) {
        g_tried = 1;
        run_table_t *t = runreg_plat_map(sizeof *t);
        if (t && (t->magic != RUN_MAGIC || t->size != sizeof *t)) {      /* new, or another version's */
            memset(t, 0, sizeof *t);
            t->size = sizeof *t;
            t->magic = RUN_MAGIC;
        }
        g_t = t;
        if (!t) fprintf(stderr, "[runreg] no table of running machines - each one is on its own\n");
    }
    return g_t;
}
static int alive(const run_slot_t *s) { return s->pid && s->start && runreg_plat_start(s->pid) == s->start; }

static run_slot_t *find(const char *dir)             /* the live one first: an ended slot of the same folder may stay */
{
    run_table_t *t = table();
    run_slot_t *old = NULL;
    for (int i = 0; t && i < RUN_SLOTS; i++) {
        run_slot_t *s = &t->s[i];
        if (!s->pid || strcmp(s->dir, dir)) continue;
        if (alive(s)) return s;
        old = s;
    }
    return old;
}
static void note_disks(run_slot_t *s)
{
    const char *d = getenv("KVM_HOST_DISKS");
    snprintf(s->disks, sizeof s->disks, "%s", d ? d : "");
}
static run_slot_t *take(const char *dir, uint32_t pid)
{
    run_table_t *t = table();
    if (!t || strlen(dir) >= sizeof t->s[0].dir) return NULL;
    run_slot_t *s = find(dir);
    for (int i = 0; !s && i < RUN_SLOTS; i++) if (!t->s[i].pid) s = &t->s[i];
    for (int i = 0; !s && i < RUN_SLOTS; i++) if (!alive(&t->s[i])) s = &t->s[i];
    if (!s) return NULL;
    memset(s, 0, sizeof *s);
    s->core = s->wheel = -1;
    snprintf(s->dir, sizeof s->dir, "%s", dir);
    s->start = runreg_plat_start(pid);
    s->pid = pid;
    return s;
}

void runreg_enter(const char *dir)
{
    const uint32_t me = runreg_plat_pid(), was = runreg_plat_replaces();
    run_slot_t *s = dir && *dir ? find(dir) : NULL;
    if (s && alive(s) && s->pid != me && s->pid != was) {   /* started twice: the first one keeps the slot */
        fprintf(stderr, "[runreg] %s already runs (process %u)\n", dir, s->pid);
        return;
    }
    if (s && alive(s)) {                              /* the Manager made it, or we come out of a reset */
        s->start = runreg_plat_start(me);
        s->pid = me;
        s->usb_up = s->usb_n = 0;
        s->resetting = 0;                             /* (its cores and MAC stay its own: it takes the same ones again) */
    } else s = dir && *dir ? take(dir, me) : NULL;
    if (s) note_disks(s);
    g_me = s;
}
void runreg_resetting(void) { if (g_me) g_me->resetting = 1; }
void runreg_leave(void)     { if (g_me) g_me->left = 1; }
int  runreg_take_request(void)
{
    if (!g_me || !__atomic_load_n(&g_me->req, __ATOMIC_RELAXED)) return RUN_REQ_NONE;
    return (int)__atomic_exchange_n(&g_me->req, RUN_REQ_NONE, __ATOMIC_ACQ_REL);
}
void runreg_set_core(int core) { if (g_me) g_me->core = core; }
void runreg_set_wheel(int core) { if (g_me) g_me->wheel = core; }
static uint64_t others(int wheel)
{
    uint64_t m = 0;
    for (int i = 0; g_me && i < RUN_SLOTS; i++) {
        const run_slot_t *s = &g_t->s[i];
        const int c = wheel ? s->wheel : s->core;
        if (s != g_me && s->pid && c >= 0 && c < 64 && alive(s)) m |= 1ull << c;
    }
    return m;
}
uint64_t runreg_other_cores(void)  { return others(0); }
uint64_t runreg_other_wheels(void) { return others(1); }
int runreg_claim_mac(const uint8_t mac[6])
{
    if (!g_me) return 1;
    for (int i = 0; i < RUN_SLOTS; i++) {
        const run_slot_t *s = &g_t->s[i];
        if (s != g_me && s->mac_set && !memcmp(s->mac, mac, 6) && alive(s)) return 0;
    }
    memcpy(g_me->mac, mac, 6);
    g_me->mac_set = 1;
    return 1;
}

void runreg_add(const char *dir, uint32_t pid)
{
    run_slot_t *s = find(dir);
    if (s && s->pid == pid && alive(s)) return;       /* it was quicker than we are */
    s = take(dir, pid);
    if (s) note_disks(s);
}
int runreg_disk_user(const char *disk, char *who, int cap)
{
    run_table_t *t = table();
    const size_t n = strlen(disk);
    for (int i = 0; t && i < RUN_SLOTS; i++) {
        const run_slot_t *s = &t->s[i];
        for (const char *f = s->pid ? s->disks : ""; *f; ) {
            if (!strncmp(f, disk, n) && (!f[n] || f[n] == ':' || f[n] == ',')) {
                if (!alive(s)) break;
                const char *b = strrchr(s->dir, '/');
                snprintf(who, (size_t)cap, "%s", b ? b + 1 : s->dir);
                return 1;
            }
            f += strcspn(f, ",");
            if (*f) f++;
        }
    }
    return 0;
}
run_state_t runreg_state(const char *dir, uint32_t *pid)
{
    const run_slot_t *s = find(dir);
    if (pid) *pid = s ? s->pid : 0;
    return !s ? RUN_NOT : alive(s) ? RUN_ON : s->left ? RUN_ENDED : RUN_DIED;
}
int runreg_any(int resetting)
{
    run_table_t *t = table();
    for (int i = 0; t && i < RUN_SLOTS; i++)
        if (!t->s[i].manager && (!resetting || t->s[i].resetting) && alive(&t->s[i])) return 1;
    return 0;
}
int runreg_request(const char *dir, int req)
{
    run_slot_t *s = find(dir);
    if (!s || !alive(s)) return 0;
    __atomic_store_n(&s->req, (uint32_t)req, __ATOMIC_RELEASE);
    return 1;
}

/* ---- stage 2: one screen for all of them (bare metal · host/seat.c) ---- */
static run_slot_t *by_pid(uint32_t pid)
{
    run_table_t *t = table();
    run_slot_t *hit = NULL;
    for (int i = 0; t && pid && i < RUN_SLOTS; i++) {
        run_slot_t *s = &t->s[i];
        if (s->pid != pid) continue;
        if (alive(s)) return s;
        if (!hit || s->mru > hit->mru) hit = s;       /* ended just now */
    }
    return hit;
}
void runreg_enter_manager(const char *dir) { runreg_enter(dir); if (g_me) g_me->manager = 1; }
int runreg_manager_there(const char *dir, uint32_t *pid)
{
    for (int i = 0; i < 50; i++) {
        const run_slot_t *s = find(dir);
        if (!s || !alive(s) || s->pid == runreg_plat_pid() || s->pid == runreg_plat_replaces()) return 0;
        if (pid) *pid = s->pid;
        if (!s->left) return 1;
        usleep(100000);
    }
    return 0;
}
void runreg_note_setup(const char *dir) { if (g_me) snprintf(g_me->setup, sizeof g_me->setup, "%s", dir ? dir : ""); }
void runreg_busy(int on) { if (g_me) g_me->busy = (uint32_t)on; }
int  runreg_in_setup(const char *dir)
{
    run_table_t *t = table();
    for (int i = 0; t && i < RUN_SLOTS; i++) if (t->s[i].manager && !strcmp(t->s[i].setup, dir) && alive(&t->s[i])) return 1;
    return 0;
}
int runreg_programs(run_prog_t *out, int cap)
{
    run_table_t *t = table();
    int n = 0;
    for (int i = 0; t && i < RUN_SLOTS && n < cap; i++) {
        const run_slot_t *s = &t->s[i];
        if (!alive(s) || s->left) continue;           /* (left: it has said good-bye and is about to be gone) */
        run_prog_t p = { .pid = s->pid, .mru = s->mru, .button = s->button, .knows = (int)s->knows, .manager = (int)s->manager,
                         .busy = s->setup[0] ? RUN_BUSY_SETUP : s->busy ? RUN_BUSY_WORK : RUN_BUSY_NO };
        const char *b = strrchr(s->dir, '/');
        snprintf(p.name, sizeof p.name, "%.63s", s->manager ? "OS Adapter Manager" : b ? b + 1 : s->dir);
        int k = n++;
        while (k > 0 && out[k - 1].mru < p.mru) { out[k] = out[k - 1]; k--; }
        out[k] = p;
    }
    return n;
}
uint32_t runreg_front(void) { run_table_t *t = table(); return t ? __atomic_load_n(&t->front, __ATOMIC_ACQUIRE) : 0; }
void runreg_set_front(uint32_t pid)
{
    run_table_t *t = table();
    if (!t) return;
    run_slot_t *s = by_pid(pid);
    if (s) s->mru = __atomic_add_fetch(&t->mru, 1, __ATOMIC_ACQ_REL);
    __atomic_store_n(&t->front, pid, __ATOMIC_RELEASE);
    runreg_usb_wake();
}
static const run_slot_t *front_machine(void)
{
    run_table_t *t = table();
    if (!t) return NULL;
    const uint32_t pid = getenv("OSA_APPLIANCE") ? runreg_front() : __atomic_load_n(&t->focus, __ATOMIC_ACQUIRE);
    const run_slot_t *s = by_pid(pid);
    return s && !s->manager && !s->left && alive(s) ? s : NULL;
}
int runreg_machines(void)
{
    run_table_t *t = table();
    int n = 0;
    for (int i = 0; t && i < RUN_SLOTS; i++) n += !t->s[i].manager && !t->s[i].left && alive(&t->s[i]);
    return n;
}
int runreg_role(void)
{
    const run_slot_t *f = g_me ? front_machine() : NULL;
    return !f || runreg_machines() < 2 ? RUN_ROLE_EQUAL : f == g_me ? RUN_ROLE_FRONT : RUN_ROLE_BACK;
}
void runreg_focus(int on)
{
    if (!g_me || g_me->manager) return;
    uint32_t me = g_me->pid;
    if (on) __atomic_store_n(&g_t->focus, me, __ATOMIC_RELEASE);
    else    __atomic_compare_exchange_n(&g_t->focus, &me, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);   /* (another window may have it already) */
}
#define LENDS 0x80000000u
void     runreg_set_load(uint32_t percent, int lends) { if (g_me) g_me->load = percent | (lends ? LENDS : 0); }
uint32_t runreg_front_load(void) { const run_slot_t *f = front_machine(); return f ? f->load & ~LENDS : 0; }
uint64_t runreg_lent_cores(void)
{
    uint64_t m = 0;
    for (int i = 0; g_t && i < RUN_SLOTS; i++) {
        const run_slot_t *s = &g_t->s[i];
        if (s != g_me && (s->load & LENDS) && s->core >= 0 && s->core < 64 && alive(s)) m |= 1ull << s->core;
    }
    return m;
}
uint64_t runreg_front_core(void) { const run_slot_t *f = front_machine(); return f && f->core >= 0 && f->core < 64 ? 1ull << f->core : 0; }
int runreg_running(void)
{
    run_table_t *t = table();
    int n = 0;
    for (int i = 0; t && i < RUN_SLOTS; i++) n += alive(&t->s[i]);
    return n;
}
void runreg_reset(void)
{
    run_table_t *t = table();
    if (!t || runreg_running()) return;
    const uint32_t vol = t->vol;
    memset(t, 0, sizeof *t);
    t->size = sizeof *t; t->vol = vol; t->magic = RUN_MAGIC;
}
void     runreg_set_lit(uint32_t pid) { run_table_t *t = table(); if (t) __atomic_store_n(&t->lit, pid, __ATOMIC_RELEASE); }
uint32_t runreg_lit(void) { run_table_t *t = table(); return t ? __atomic_load_n(&t->lit, __ATOMIC_ACQUIRE) : 0; }
int runreg_alive(uint32_t pid) { const run_slot_t *s = by_pid(pid); return s && alive(s) && !s->left; }
void runreg_tell(uint32_t pid, const char *say, int bad, int open_switcher)
{
    run_slot_t *s = by_pid(pid);
    if (!s) return;
    if (say) { snprintf(s->say, sizeof s->say, "%s", say); s->say_bad = (uint32_t)bad; }
    s->say_open |= open_switcher ? 1u : 0u;
    __atomic_add_fetch(&s->say_gen, 1, __ATOMIC_RELEASE);
}
int runreg_told(char *say, int cap, int *bad, int *open_switcher)
{
    if (!g_me || __atomic_load_n(&g_me->say_gen, __ATOMIC_ACQUIRE) == g_me->say_seen) return 0;
    g_me->say_seen = g_me->say_gen;
    snprintf(say, (size_t)cap, "%s", g_me->say);
    *bad = (int)g_me->say_bad;
    *open_switcher = (int)g_me->say_open;
    g_me->say[0] = 0; g_me->say_bad = g_me->say_open = 0;
    return 1;
}
int runreg_ended(uint32_t pid, char *name, int cap, int *manager)
{
    const run_slot_t *s = by_pid(pid);
    if (!s) return -1;
    const char *b = strrchr(s->dir, '/');
    snprintf(name, (size_t)cap, "%s", b ? b + 1 : s->dir);
    *manager = (int)s->manager;
    return s->left ? 1 : 0;
}
int runreg_button(uint32_t pid)
{
    run_slot_t *s = by_pid(pid);
    if (!s || !alive(s) || s->manager) return 0;
    s->button = 0;
    __atomic_store_n(&s->req, RUN_REQ_BUTTON, __ATOMIC_RELEASE);
    return 1;
}
void runreg_knows_button(int on) { if (g_me && g_me->knows != (uint32_t)on) g_me->knows = (uint32_t)on; }
int  runreg_button_known(uint32_t pid) { run_slot_t *s = by_pid(pid); return s && s->knows; }
void runreg_button_state(int st) { if (g_me) g_me->button = (uint32_t)st; }
int runreg_ask_off(uint32_t pid)
{
    run_slot_t *s = by_pid(pid);
    if (!s || !alive(s)) return 0;
    __atomic_store_n(&s->req, RUN_REQ_OFF, __ATOMIC_RELEASE);
    return 1;
}
int  runreg_off_stage(uint64_t *t0_ms) { run_table_t *t = table(); if (t0_ms) *t0_ms = t ? t->off_t0 : 0; return t ? (int)t->off_stage : RUN_OFF_NO; }
void runreg_set_off_stage(int st, uint64_t t0_ms) { run_table_t *t = table(); if (t) { t->off_t0 = t0_ms; t->off_stage = (uint32_t)st; } }
void runreg_peek(uint64_t now_ms) { run_table_t *t = table(); if (t) __atomic_store_n(&t->peek, now_ms, __ATOMIC_RELEASE); }
uint64_t runreg_peeked(void) { return g_t ? __atomic_load_n(&g_t->peek, __ATOMIC_ACQUIRE) : 0; }
uint32_t *runreg_thumb(uint32_t pid)
{
    const run_slot_t *s = by_pid(pid);
    uint32_t *m = s ? thumbs() : NULL;
    return m ? m + (size_t)(s - g_t->s) * RUN_THUMB_W * RUN_THUMB_H : NULL;
}
uint32_t runreg_thumb_gen(uint32_t pid) { const run_slot_t *s = by_pid(pid); return s ? __atomic_load_n(&s->thumb_gen, __ATOMIC_ACQUIRE) : 0; }
void runreg_thumb_done(void) { if (g_me) __atomic_add_fetch(&g_me->thumb_gen, 1, __ATOMIC_RELEASE); }
int runreg_claim_disk(const char *path)
{
    char who[80];
    if (!g_me || !path) return 1;
    const size_t o = strlen(g_me->disks), n = strlen(path);
    for (const char *f = g_me->disks; *f; f += strcspn(f, ","), f += *f == ',')
        if (!strncmp(f, path, n) && (!f[n] || f[n] == ',' || f[n] == ':')) return 1;
    if (runreg_disk_user(path, who, sizeof who)) return 0;
    if (o + n + 2 <= sizeof g_me->disks) snprintf(g_me->disks + o, sizeof g_me->disks - o, "%s%s", o ? "," : "", path);
    return 1;
}
void runreg_drop_disk(const char *path)
{
    if (!g_me || !path) return;
    const size_t n = strlen(path);
    for (char *f = g_me->disks; *f; f += strcspn(f, ","), f += *f == ',') {
        if (strncmp(f, path, n) || (f[n] && f[n] != ',' && f[n] != ':')) continue;
        const char *next = f + strcspn(f, ",");
        if (*next) memmove(f, next + 1, strlen(next + 1) + 1);
        else { *f = 0; if (f > g_me->disks) f[-1] = 0; }
        return;
    }
}

uint32_t runreg_usb_gen(void)  { return g_t ? __atomic_load_n(&g_t->usb_gen, __ATOMIC_ACQUIRE) : 0; }
void     runreg_usb_wake(void) { run_table_t *t = table(); if (t) __atomic_add_fetch(&t->usb_gen, 1, __ATOMIC_ACQ_REL); }
void runreg_usb_say(int up, const run_usb_t *v, int n)
{
    if (!g_me) return;
    int same = g_me->usb_up == (uint32_t)up && g_me->usb_n == (uint32_t)n;
    for (int i = 0; same && i < n; i++) same = g_me->usb[i].key == v[i].key && g_me->usb[i].st == v[i].st;
    if (same) return;
    __atomic_store_n(&g_me->usb_n, 0, __ATOMIC_SEQ_CST);     /* a reader in between finds nothing and waits: it is woken below */
    for (int i = 0; i < n; i++) g_me->usb[i] = v[i];
    __atomic_store_n(&g_me->usb_n, (uint32_t)n, __ATOMIC_RELEASE);
    __atomic_store_n(&g_me->usb_up, (uint32_t)up, __ATOMIC_RELEASE);
    runreg_usb_wake();
}
static uint32_t usb_says(const run_slot_t *s, uint64_t key)
{
    const uint32_t n = __atomic_load_n(&s->usb_n, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; key && i < n && i < RUN_USB_MAX; i++) if (s->usb[i].key == key) return s->usb[i].st;
    return 0;
}
int runreg_usb_turn(uint64_t key, uint64_t com, char *who, int cap)
{
    if (!g_me) return RUN_TURN_YES;
    const uint32_t front = runreg_front();
    int wait = 0, front_machine = 0;
    for (int i = 0; i < RUN_SLOTS; i++) {
        const run_slot_t *s = &g_t->s[i];
        if (s == g_me || s->manager || !alive(s)) continue;
        const uint32_t st = usb_says(s, key), up = __atomic_load_n(&s->usb_up, __ATOMIC_ACQUIRE);
        if (st >= RUN_USB_KEEP || usb_says(s, com) >= RUN_USB_KEEP) {
            const char *b = strrchr(s->dir, '/');
            if (who) snprintf(who, (size_t)cap, "%s", b ? b + 1 : s->dir);
            return RUN_TURN_HELD;
        }
        if (s->left) continue;                        /* on its way out: it may still have something, it wants nothing */
        front_machine |= s->pid == front;
        if (s->mru < g_me->mru) continue;
        wait |= st ? st == RUN_USB_WANT : !up || up == RUN_USB_LISTS || (up == RUN_USB_COM && com);
    }
    if (front == g_me->pid) return RUN_TURN_YES;
    return front_machine && !wait ? RUN_TURN_YES : RUN_TURN_WAIT;     /* (the Manager in front: it stays with the computer) */
}
uint32_t runreg_prefs(int saved)
{
    run_table_t *t = table();
    if (!t) return 0;
    return saved ? __atomic_add_fetch(&t->prefs, 1, __ATOMIC_ACQ_REL) : __atomic_load_n(&t->prefs, __ATOMIC_ACQUIRE);
}
int runreg_volume(int set)
{
    run_table_t *t = table();
    if (!t) return -1;
    if (set >= 0) __atomic_store_n(&t->vol, 0x10000u | (uint32_t)set, __ATOMIC_RELEASE);
    const uint32_t v = __atomic_load_n(&t->vol, __ATOMIC_ACQUIRE);
    return v ? (int)(v & 0xFFFFu) : -1;
}
