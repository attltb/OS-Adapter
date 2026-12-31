/*
 * cpu_pin.c — §vcpu-pin: vCPU 스레드에 코어 하나를 준다 (호스트 스케줄러 배치).
 *
 * vCPU 스레드(= 메인 스레드, `vcpu_session`)는 스스로 잠드는 일이 거의 없이 코어 하나를 계속 쓴다.
 * 그래서 초당 수천 번 깨어나는 우리 자신의 다른 스레드(렌더·오디오·타이머·입력 …)가 같은 코어에서
 * 깨면 그때마다 vCPU 를 밀어낸다.  실측 2026-09-26 (Quake, 한가한 4 코어 호스트): vCPU 가 5 초당
 * 2천~1.1만 번 선점, 런큐 대기 82~343 ms.  vCPU 를 코어 하나에, 나머지를 그 밖 코어에 두자 선점 12~29 번 ·
 * 대기 ≈1 ms, Quake 약 51 → 55.5 fps.
 *
 * ★스레드는 «만든 스레드의» 코어 지정을 물려받는다 — 라이브러리(SDL·ALSA·pulse)가 만드는 스레드도,
 *   vCPU 가 나중에 만드는 스레드도 있어서 생성 자리에서는 다 못 잡는다.  그래서 지킴이 스레드가 1 초마다
 *   `/proc/self/task` 를 훑어 vCPU 가 아닌 스레드를 «나머지» 코어로 다시 보낸다 (이미 맞으면 건드리지 않는다).
 * ★재부팅(execv)은 부른 스레드의 코어 지정을 새 이미지에 물려준다 — `host_vcpu_pin_release` 가 exec 앞에서
 *   원래 지정을 되돌린다 (`reset.c`).
 *
 * 노브 `VCPU_PIN`: (없음)/`auto` = 쓸 수 있는 코어가 3 개 이상이면 켠다 (vCPU = 마지막 코어) · `0` = 끔 ·
 *   `<n>` = vCPU 를 코어 n 에.  「쓸 수 있는 코어」는 시작 때의 프로세스 지정이다 (밖에서 건 taskset 을 존중한다).
 * ★§vcpu-isol — 커널이 코어를 격리했으면 (`isolcpus=` → `/sys/devices/system/cpu/isolated` · `nohz_full=` →
 *   `…/nohz_full`, 어플라이언스의 `grub.cfg` 는 `nohz_full=N` — `isolcpus=` 는 플래그 파서가 `N` 을 플래그로 먹어 못 쓴다)
 *   auto 는 vCPU 를 «마지막 격리 코어» 에 두고 나머지 스레드는 시작 지정에서 격리 코어를 뺀 하우스키핑 코어에
 *   둔다.  그리고 장치 IRQ 의 affinity 를 하우스키핑 코어로 옮긴다 (`/proc/irq` — root 일 때만 된다: 어플라이언스는 root 라 된다,
 *   dev-box 는 권한이 없어 그대로).  명령줄의 `irqaffinity=` 는 «N 만 빼고» 를 못 적어서 여기서 한다.
 */
#define _GNU_SOURCE
#include <sched.h>
#include <pthread.h>
#include <errno.h>
#include <semaphore.h>
#include <time.h>
#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/resource.h>
#include <fcntl.h>
#include <stdint.h>
#include <cpuid.h>
#include "tools/serial.h"
#include "host/cpu_pin.h"
#include "host/runreg.h"

static cpu_set_t g_pin_orig;          /* 시작 때의 프로세스 지정 (exec 앞에서 되돌린다) */
static cpu_set_t g_pin_others;        /* vCPU 가 아닌 스레드의 코어 */
static pid_t     g_pin_vcpu_tid;      /* 0 = 꺼짐 */
static int       g_pin_core = -1;
static cpu_set_t g_pin_wide;          /* §multi-cores — g_pin_others when nothing is narrowed: the threads that never move */
static pid_t     g_pin_keep[4];       /* … those threads (host_pin_keep_wide) */
static pthread_t g_pin_vcpu_th;
static cpu_set_t g_pin_sib[64];       /* a core's SMT threads, itself too */
static sem_t     g_pin_nudge;
static int       g_pin_nudge_on;
static int       g_pin_root;          /* bare metal */
static int       g_pin_lends;         /* §multi-cores — bare metal, a 3D machine in the back: our threads but the virtual CPU are niced */
#define PIN_NICE 11                   /* (a value nobody else here uses: only what we set is taken back) */
static struct pin_thr { pid_t tid; UINT64 ns; unsigned pct; int core; } g_pin_thr[64];      /* … the front one: its threads' use */
static int       g_pin_nthr;
static int pin_read_cpulist(const char *path, cpu_set_t *out);

static pid_t pin_gettid(void) { return (pid_t)syscall(SYS_gettid); }

/* tid 0 = the calling thread */
static void pin_nice(pid_t tid, int low)
{
    const int nice = low ? PIN_NICE : 0, had = low ? 0 : PIN_NICE;
    if (getpriority(PRIO_PROCESS, (id_t)tid) == had) setpriority(PRIO_PROCESS, (id_t)tid, nice);
}

/* vCPU 가 아닌 스레드를 «나머지» 코어로.  이미 맞는 스레드는 건드리지 않는다. */
static unsigned pin_sweep(void)
{
    DIR *d = opendir("/proc/self/task");
    struct dirent *de;
    unsigned moved = 0;
    const pid_t me = pin_gettid();
    if (!d) return 0;
    while ((de = readdir(d)) != NULL) {
        pid_t tid = (pid_t)atoi(de->d_name);
        cpu_set_t cur;
        if (tid <= 0) continue;
        const cpu_set_t *to = &g_pin_others;
        for (int i = 0; i < 4; i++) if (__atomic_load_n(&g_pin_keep[i], __ATOMIC_ACQUIRE) == tid) to = &g_pin_wide;
        if (g_pin_root) pin_nice(tid, g_pin_lends && to == &g_pin_others && tid != me && tid != g_pin_vcpu_tid);     /* (me: who takes it back) */
        cpu_set_t one;
        for (int i = 0; i < g_pin_nthr; i++) if (g_pin_thr[i].tid == tid && g_pin_thr[i].core >= 0) {
            CPU_ZERO(&one); CPU_SET(g_pin_thr[i].core, &one); to = &one;
        }
        if (tid == g_pin_vcpu_tid && g_pin_core >= 0) continue;
        if (sched_getaffinity(tid, sizeof cur, &cur) == 0 && CPU_EQUAL(&cur, to)) continue;
        if (sched_setaffinity(tid, sizeof *to, to) == 0) moved++;
    }
    closedir(d);
    return moved;
}

/* §multi-cores — what our threads but the virtual CPU used since the last time, in % of one core */
static unsigned pin_load(void)
{
    static UINT64 cpu0, t0;
    struct timespec a, b, n;
    clockid_t vc;
    if (!g_pin_vcpu_tid) return 0;                                      /* (the first call: before the keeper) */
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &a) || pthread_getcpuclockid(g_pin_vcpu_th, &vc) || clock_gettime(vc, &b)) return 0;
    clock_gettime(CLOCK_MONOTONIC, &n);
#define PIN_NS(x) ((UINT64)(x).tv_sec * 1000000000ull + (UINT64)(x).tv_nsec)
    const UINT64 cpu = PIN_NS(a) - PIN_NS(b), t = PIN_NS(n);
    static unsigned last;
    if (t0 && t - t0 < 300000000ull) return last;                       /* (nudged: too short to tell) */
    if (t0 && cpu >= cpu0) last = (unsigned)((cpu - cpu0) * 100u / (t - t0));
    cpu0 = cpu; t0 = t;
    return last;
}

/* §multi-cores — the front machine, bare metal: more busy threads than free cores = the lightest of them, one for each core that is
 * lent (its owner's threads are niced: ours gets about two thirds of it). */
static void pin_borrow(int cores, UINT64 lent)
{
    static UINT64 t0;
    static struct pin_thr now[64];
    struct timespec c;
    struct dirent *de;
    int n = 0, busy = 0, away = 0;
    DIR *d;
    if (!lent) { g_pin_nthr = 0; t0 = 0; return; }
    clock_gettime(CLOCK_MONOTONIC, &c);
    const UINT64 t = PIN_NS(c), dt = t - t0;
    if (t0 && dt < 300000000ull) return;                                /* (nudged: too short to tell) */
    if (!(d = opendir("/proc/self/task"))) return;
    while ((de = readdir(d)) != NULL && n < 64) {
        const pid_t tid = (pid_t)atoi(de->d_name);
        int keep = tid <= 0 || tid == g_pin_vcpu_tid;
        for (int i = 0; i < 4; i++) keep |= g_pin_keep[i] == tid;
        if (keep || clock_gettime((clockid_t)((~(unsigned)tid << 3) | 6u), &c)) continue;          /* (a thread's CPU clock) */
        struct pin_thr *p = &now[n++];
        *p = (struct pin_thr){ tid, PIN_NS(c), 0, -1 };
        for (int i = 0; t0 && i < g_pin_nthr; i++) if (g_pin_thr[i].tid == tid && p->ns >= g_pin_thr[i].ns) {
            p->pct = (unsigned)((p->ns - g_pin_thr[i].ns) * 100u / dt);
            if (g_pin_thr[i].core >= 0 && (lent >> g_pin_thr[i].core & 1) && p->pct >= 15u) { p->core = g_pin_thr[i].core; away++; }
        }
        busy += p->pct >= 30u || p->core >= 0;
    }
    closedir(d);
    for (int i = 0; i < n && busy - away < cores; i++) if (now[i].core >= 0) { now[i].core = -1; away--; }      /* a free core is better */
    for (int core = 0; core < 64 && busy - away > cores; core++) {
        int taken = !(lent >> core & 1), pick = -1;
        for (int i = 0; i < n; i++) taken |= now[i].core == core;
        for (int i = 0; !taken && i < n; i++)
            if (now[i].core < 0 && now[i].pct >= 30u && (pick < 0 || now[i].pct < now[pick].pct)) pick = i;
        if (pick >= 0) { now[pick].core = core; away++; }
    }
    memcpy(g_pin_thr, now, sizeof now);
    g_pin_nthr = n; t0 = t;
}
#undef PIN_NS

/* §multi — 다른 머신의 vCPU 코어에도 우리 다른 스레드를 두지 않는다 (남는 코어가 있을 때) · 켜지고 꺼질 때마다 달라진다 */
static void pin_others_update(void)
{
    const UINT64 other = runreg_other_cores();
    cpu_set_t o = g_pin_orig, w, own, f;
    if (g_pin_core >= 0) CPU_CLR(g_pin_core, &o);
    w = o;
    for (UINT64 m = other, c = 0; m; m >>= 1, c++) if (m & 1) CPU_CLR((int)c, &w);
    if (g_pin_core < 0 || !CPU_COUNT(&w)) w = o;
    g_pin_wide = w;
    /* §multi-cores (cpu_share.c) — in the back, while the front machine needs the shared cores: our own core and its SMT thread.
     * A machine that found no core of its own goes to the ones of the other machines in the back. */
    CPU_ZERO(&own);
    if (g_pin_core >= 0) { if (g_pin_core < 64) own = g_pin_sib[g_pin_core]; CPU_SET(g_pin_core, &own); }
    else for (int c = 0; c < 64; c++) if ((other & ~runreg_front_core()) >> c & 1) CPU_SET(c, &own);
    CPU_AND(&f, &own, &g_pin_orig);
    if (g_pin_core >= 0) CPU_SET(g_pin_core, &f);                       /* (an isolated core is not in the start-up set) */
    /* the physical cores without a virtual CPU */
    int cores = 0;
    cpu_set_t seen;
    CPU_ZERO(&seen);
    for (int c = 0; c < 64; c++) if ((other >> c & 1) || c == g_pin_core) CPU_OR(&seen, &seen, &g_pin_sib[c]);
    for (int c = 0; c < CPU_SETSIZE; c++) if (CPU_ISSET(c, &g_pin_orig) && !CPU_ISSET(c, &seen)) {
        cores++;
        CPU_SET(c, &seen);
        if (c < 64) CPU_OR(&seen, &seen, &g_pin_sib[c]);
    }
    const unsigned load = pin_load();
    const int as = host_pin_share(cores, load), narrow = as == PIN_BACK && CPU_COUNT(&f);
    static int light;
    if (!narrow || !g_pin_root || g_pin_core < 0) g_pin_lends = 0;
    else if (load >= 30u) { g_pin_lends = 1; light = 0; }
    else if (load >= 10u) light = 0;
    else if (++light >= 4) g_pin_lends = 0;                             /* (the game ended) */
    runreg_set_load(load, g_pin_lends);
    if (g_pin_root) pin_borrow(cores, as == PIN_FRONT ? runreg_lent_cores() : 0);
    g_pin_others = narrow ? f : w;
}
void host_pin_keep_wide(void)
{
    const pid_t t = pin_gettid();
    for (int i = 0; i < 4; i++) {
        pid_t none = 0;
        if (g_pin_keep[i] == t || __atomic_compare_exchange_n(&g_pin_keep[i], &none, t, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
    }
}
void host_pin_nudge(void) { if (__atomic_load_n(&g_pin_nudge_on, __ATOMIC_ACQUIRE)) sem_post(&g_pin_nudge); }

void host_pin_to_others(int tid)
{
    if (!g_pin_vcpu_tid) return;
    sched_setaffinity((pid_t)tid, sizeof g_pin_wide, &g_pin_wide);
}

/* /proc/interrupts 의 LOC(로컬 타이머) 줄에서 코어 c 의 값 — 없으면 0 */
static UINT64 pin_loc_count(int c)
{
    char line[1024]; FILE *f = fopen("/proc/interrupts", "r"); UINT64 v = 0;
    if (!f) return 0;
    while (fgets(line, sizeof line, f)) {
        char *p = line; while (*p == ' ') p++;
        if (strncmp(p, "LOC:", 4)) continue;
        p += 4;
        for (int i = 0; i <= c; i++) { char *e; unsigned long long x = strtoull(p, &e, 10); if (e == p) { v = 0; break; } v = x; p = e; }
        break;
    }
    fclose(f);
    return v;
}
static void *pin_keeper(void *arg)
{
    unsigned t = 0; UINT64 loc0 = 0;
    (void)arg;
    for (;;) {
        pin_others_update();
        /* 어플라이언스엔 셸이 없다 — 시작 10 s 뒤 vCPU 코어의 틱 비율을 한 번 (nohz_full 이 실제로 틱을 세웠나) */
        if (g_pin_core >= 0 && t == 5u) loc0 = pin_loc_count(g_pin_core);
        if (g_pin_core >= 0 && t == 15u)
            serial_printf("[pin] vCPU 코어 %u 의 로컬 타이머 인터럽트 %u /s (10 s 평균 — nohz_full 이면 1000 보다 훨씬 작아야 한다)\n",
                          (UINT64)g_pin_core, (UINT64)((pin_loc_count(g_pin_core) - loc0) / 10u));
        t++;
        pin_sweep();
        struct timespec to;
        clock_gettime(CLOCK_REALTIME, &to);
        to.tv_sec++;
        while (sem_timedwait(&g_pin_nudge, &to) != 0 && errno == EINTR) {}
    }
    return NULL;
}

/* cpulist ("3" · "2-3,5") → 집합.  없거나 비면 0 개 */
static int pin_read_cpulist(const char *path, cpu_set_t *out)
{
    char buf[256]; FILE *f = fopen(path, "r"); int n = 0;
    CPU_ZERO(out);
    if (!f) return 0;
    if (!fgets(buf, sizeof buf, f)) { fclose(f); return 0; }
    fclose(f);
    for (char *p = buf; *p && *p != '\n'; ) {
        char *e; long a = strtol(p, &e, 10), b;
        if (e == p) break;
        b = a; p = e;
        if (*p == '-') { b = strtol(p + 1, &e, 10); p = e; }
        for (long c = a; c <= b && c < CPU_SETSIZE; c++) if (c >= 0) { CPU_SET((int)c, out); n++; }
        if (*p == ',') p++;
    }
    return n;
}
/* §vcpu-isol — 장치 IRQ 를 하우스키핑 코어로 (best effort · root 만).  돌려주는 값 = 옮긴 IRQ 수 */
static unsigned pin_steer_irqs(const cpu_set_t *hk)
{
    char list[256]; size_t o = 0; unsigned n = 0; UINT64 mask = 0;
    DIR *d; struct dirent *de;
    for (int c = 0; c < CPU_SETSIZE && o + 8u < sizeof list; c++)
        if (CPU_ISSET(c, hk)) { o += (size_t)snprintf(list + o, sizeof list - o, "%s%d", o ? "," : "", c); if (c < 64) mask |= 1ull << c; }
    if (!o) return 0;
    {   FILE *f = fopen("/proc/irq/default_smp_affinity", "w");
        if (f) { fprintf(f, "%llx\n", (unsigned long long)mask); fclose(f); } }
    if (!(d = opendir("/proc/irq"))) return 0;
    while ((de = readdir(d)) != NULL) {
        char path[320]; FILE *f; int ok;
        if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
        snprintf(path, sizeof path, "/proc/irq/%s/smp_affinity_list", de->d_name);
        if (!(f = fopen(path, "w"))) continue;
        ok = fprintf(f, "%s\n", list) > 0;
        if (fclose(f) == 0 && ok) n++;                                   /* 관리 IRQ 는 커널이 거절한다 (isolcpus=managed_irq 가 맡는다) */
    }
    closedir(d);
    return n;
}

/* §vcpu-gov — vCPU 코어의 클럭 조절기를 performance 로 (어플라이언스만 — appliance-init 의 OSA_APPLIANCE=1 · VMM 은 PID 1 이 아니라 자식이다 · 12-13 전엔 getpid()==1 이라 안 탔다).
 * nohz_full 코어에서 vCPU 가 링 0 VM 안에 몇 초씩 머물면 호스트 틱이 없어 schedutil 이 클럭을 다시 안 본다 —
 * 마지막에 정한 클럭(1.5 GHz 일 수도 3.5 GHz 일 수도)에 붙어 판마다 2~3 배가 갈린다 (실측 2026-10-20 Sandra ·
 * 10-23 Doom2 timedemo: `[pace] 속도` 2 ↔ 4 가 코어 클럭 1.6 ↔ 3.5 GHz 와 같이 움직인다).  어플라이언스 커널의 기본은
 * userspace 다.  dev-box 는 호스트 설정이라 바꾸지 않는다 (root 인 new-drm 이 끝난 뒤에도 남는다) — 상태만 알린다. */
static void pin_set_governor(int core)
{
    char path[96], cur[32] = "";
    FILE *f;
    snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_governor", core);
    if ((f = fopen(path, "r")) != NULL) { if (!fgets(cur, sizeof cur, f)) cur[0] = 0; fclose(f); }
    cur[strcspn(cur, "\n")] = 0;
    if (!cur[0]) { serial_printf("[pin] 코어 %u: cpufreq 없음 — 클럭 조절기 그대로\n", (UINT64)core); return; }
    if (strcmp(cur, "performance") == 0) { serial_printf("[pin] 코어 %u 클럭 조절기 performance\n", (UINT64)core); return; }
    if (!getenv("OSA_APPLIANCE")) {
        serial_printf("[pin] 코어 %u 클럭 조절기 %a — 판마다 2~3 배 흔들릴 수 있다 (echo performance | sudo tee %a)\n",
                      (UINT64)core, cur, path);
        return;
    }
    {   int ok = 0;
        if ((f = fopen(path, "w")) != NULL) { ok = fputs("performance\n", f) >= 0; if (fclose(f) != 0) ok = 0; }
        serial_printf("[pin] 코어 %u 클럭 조절기 %a → performance%a\n", (UINT64)core, cur, ok ? "" : " 실패"); }
}

/* §se-off (12-13 · 사용자 결정) — Zen 1 스택 엔진 결함 완화.  2200G (Zen 1) 의 하드웨어 가상화에서 링 3 ESP 가 call 직후 4
 * 사라지는 일이 있다 (Win98 그림판 «잘못된 연산» · QEMU-KVM 도 같음 · DE_CFG MSR 0xC0011029 bit 19 = 스택 엔진 끔 으로 8 판 중 6 → 0 ·
 * 메모 project_w98_mspaint_hv_crash_20261212).  결함 확인·추정 계열 (지금 = AMD family 17h model < 30h · Zen / Zen+) 에서만,
 * 어플라이언스 (appliance-init 이 OSA_APPLIANCE=1 · root · 번들 커널 CONFIG_X86_MSR) 에서만 vCPU 코어 (와 SMT 형제) 의 비트를 켠다 — 박스 러너는 QEMU 처럼 그대로.
 * 고정이 꺼져 있으면 vCPU 가 갈 수 있는 코어 전부.  대가 (이 PC · HV DOS) Dhrystone −7.8 % · Quake −3.7 % · 창 뜨기 · JIT 는 잡음 안.
 * 노브 STACK_ENGINE_OFF: (없음)/auto = 위 조건 · 0 = 안 함 · 1 = 어플라이언스가 아니어도 (root 일 때 · 시험용 · 계열 검사는 그대로). */
static int se_family_affected(void)
{
    unsigned a, b, c, d, fam, model;
    if (!__get_cpuid(0, &a, &b, &c, &d) || b != 0x68747541u || d != 0x69746e65u || c != 0x444d4163u) return 0;   /* AuthenticAMD */
    __get_cpuid(1, &a, &b, &c, &d);
    fam = (a >> 8) & 0xf; model = (a >> 4) & 0xf;
    if (fam == 0xf) { fam += (a >> 20) & 0xff; model |= ((a >> 16) & 0xf) << 4; }
    return fam == 0x17 && model < 0x30;
}
static int se_set_core(int core)
{
    char path[64]; uint64_t v; int fd, ok;
    snprintf(path, sizeof path, "/dev/cpu/%d/msr", core);
    if ((fd = open(path, O_RDWR)) < 0) return -1;
    ok = pread(fd, &v, 8, 0xC0011029) == 8;
    if (ok && !(v & (1ull << 19))) { v |= 1ull << 19; ok = pwrite(fd, &v, 8, 0xC0011029) == 8 && pread(fd, &v, 8, 0xC0011029) == 8 && (v & (1ull << 19)); }
    close(fd);
    return ok ? 0 : -1;
}
static void se_apply(void)
{
    const char *k = getenv("STACK_ENGINE_OFF");
    cpu_set_t set, todo; int i, n = 0, fail = 0;
    if (k && !strcmp(k, "0")) return;
    if (!se_family_affected()) return;
    if (!getenv("OSA_APPLIANCE") && !(k && !strcmp(k, "1"))) {
        serial_printf("[se-off] Zen 1 스택 엔진 결함 계열 — 어플라이언스가 아니라 그대로 (박스 러너)\n");
        return;
    }
    CPU_ZERO(&set);
    if (g_pin_core >= 0) CPU_SET(g_pin_core, &set); else sched_getaffinity(0, sizeof set, &set);
    todo = set;
    for (i = 0; i < CPU_SETSIZE; i++) if (CPU_ISSET(i, &set)) {          /* SMT 형제도 (DE_CFG 가 코어 공유인지 몰라서) */
        char p[96]; cpu_set_t sib; FILE *f;
        snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", i);
        if ((f = fopen(p, "r")) != NULL) { fclose(f); if (pin_read_cpulist(p, &sib) > 0) CPU_OR(&todo, &todo, &sib); }
    }
    for (i = 0; i < CPU_SETSIZE; i++) if (CPU_ISSET(i, &todo)) { n++; if (se_set_core(i) != 0) fail++; }
    serial_printf("[se-off] Zen 1 스택 엔진 끔 (DE_CFG bit 19) — 코어 %u 개%a%a\n", (UINT64)n,
                  g_pin_core >= 0 ? " (vCPU 코어)" : " (고정 꺼짐 · 갈 수 있는 코어 전부)", fail ? " · ★일부 실패 (/dev/cpu/N/msr)" : "");
}

/* ★§vcpu-uclamp (12-17 · 사용자 결정: 박스 러너 기본) — vCPU 스레드에 클럭 하한을 건다 (sched_setattr util_min · 권한 필요 없음 · schedutil 이 따른다).
 * 창 하나 = 수십 ms 짜리 짧은 일이라 schedutil 은 vCPU 코어를 최저 클럭에 둔다: 2200G · Win98 창 시험 내내 1.6 GHz (최대 3.5) — 걸면 데운 창이
 * 거의 절반 (메모장 14 → 8.8 · 계산기 24 → 12.9 ms).  스레드가 도는 동안만 효과가 있다 (게스트가 HLT 면 코어는 쉰다).  대가 = 일하는 동안의 전력.
 * RESET_ON_FORK — vCPU 스레드가 나중에 만드는 스레드는 물려받지 않는다.  어플라이언스는 조절기가 performance 라 안 건다.
 * 노브 VCPU_UCLAMP: (없음) = 1024 (최대) · 0 = 안 함 · 1..1024 = 그 값. */
static void uclamp_apply(void)
{
    struct { uint32_t size, policy; uint64_t flags; int32_t nice; uint32_t prio; uint64_t runtime, deadline, period; uint32_t util_min, util_max; } a;
    const char *k = getenv("VCPU_UCLAMP");
    int v = k && *k ? atoi(k) : 1024;
    if (v <= 0 || getenv("OSA_APPLIANCE")) return;
    if (v > 1024) v = 1024;
    memset(&a, 0, sizeof a);
    if (syscall(SYS_sched_getattr, 0, &a, (unsigned)sizeof a, 0) != 0) { serial_printf("[pin] vCPU 클럭 하한 — sched_getattr 실패, 안 함\n"); return; }
    a.size = sizeof a; a.flags = 0x01u /* RESET_ON_FORK */ | 0x20u /* UTIL_CLAMP_MIN */; a.util_min = (uint32_t)v;
    if (syscall(SYS_sched_setattr, 0, &a, 0) != 0) { serial_printf("[pin] vCPU 클럭 하한 — 이 커널이 받지 않음, 그대로\n"); return; }
    serial_printf("[pin] vCPU 스레드 클럭 하한 %u / 1024 (§vcpu-uclamp)\n", (UINT64)v);
}

static void pin_start(void);
static int pin_keep(void)                /* the keeper thread · 0 = it could not be made */
{
    pthread_t th;
    g_pin_vcpu_tid = pin_gettid();
    g_pin_vcpu_th = pthread_self();
    sem_init(&g_pin_nudge, 0, 0);
    if (pthread_create(&th, NULL, pin_keeper, NULL) != 0) { g_pin_vcpu_tid = 0; return 0; }
    pthread_detach(th);
    __atomic_store_n(&g_pin_nudge_on, 1, __ATOMIC_RELEASE);
    return 1;
}
int host_cores(void)
{
    const char *e = getenv("HOST_CORES");                  /* tests */
    if (e && atoi(e) > 0) return atoi(e);
    int n = 0;
    cpu_set_t sib, seen;
    CPU_ZERO(&seen);
    for (int i = 0; i < CPU_SETSIZE; i++) {
        char p[96];
        snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", i);
        if (CPU_ISSET(i, &seen)) continue;
        CPU_ZERO(&sib);
        if (pin_read_cpulist(p, &sib) <= 0) continue;      /* none there · off */
        CPU_OR(&seen, &seen, &sib);
        n++;
    }
    return n;
}
void host_vcpu_pin_start(void) { pin_start(); uclamp_apply(); se_apply(); }

static void pin_start(void)
{
    const char *v = getenv("VCPU_PIN");
    cpu_set_t vset;
    int n = 0, last = -1, i;
    g_pin_root = getenv("OSA_APPLIANCE") != NULL;

    cpu_set_t iso;
    int niso, iso_last = -1;
    if (sched_getaffinity(0, sizeof g_pin_orig, &g_pin_orig) != 0) return;
    for (i = 0; i < CPU_SETSIZE; i++) if (CPU_ISSET(i, &g_pin_orig)) { n++; last = i; }
    if (v && strcmp(v, "0") == 0) { serial_printf("[pin] VCPU_PIN=0 — 코어 고정 끔\n"); return; }
    for (i = 0; i < 64; i++) {
        char p[96];
        snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", i);
        if (pin_read_cpulist(p, &g_pin_sib[i]) <= 0) CPU_SET(i, &g_pin_sib[i]);
    }
    {   cpu_set_t nz; int nnz;                                           /* §vcpu-isol — 후보 = isolated ∪ nohz_full */
        niso = pin_read_cpulist("/sys/devices/system/cpu/isolated", &iso);
        nnz  = pin_read_cpulist("/sys/devices/system/cpu/nohz_full", &nz);
        CPU_OR(&iso, &iso, &nz);
        serial_printf("[pin] 커널 격리: isolated %u 개 · nohz_full %u 개 · 시작 지정 %u 개\n", (UINT64)niso, (UINT64)nnz, (UINT64)n); }
    for (i = 0; i < CPU_SETSIZE; i++) if (CPU_ISSET(i, &iso)) iso_last = i;
    if (iso_last >= 0) {                                                 /* 하우스키핑 = 시작 지정 − 후보 */
        n = 0;
        for (i = 0; i < CPU_SETSIZE; i++) { if (CPU_ISSET(i, &iso)) CPU_CLR(i, &g_pin_orig); if (CPU_ISSET(i, &g_pin_orig)) n++; }
        if (!n) { sched_getaffinity(0, sizeof g_pin_orig, &g_pin_orig); iso_last = -1; for (i = 0; i < CPU_SETSIZE; i++) if (CPU_ISSET(i, &g_pin_orig)) n++; }   /* 하우스키핑이 없다 — 격리 무시 */
    }
    if (v && *v && strcmp(v, "auto") != 0) {
        int c = atoi(v);
        if (c < 0 || c >= CPU_SETSIZE || !(CPU_ISSET(c, &g_pin_orig) || CPU_ISSET(c, &iso)) || n < 1 || (CPU_ISSET(c, &g_pin_orig) && n < 2)) {
            serial_printf("[pin] VCPU_PIN=%a — 쓸 수 있는 코어가 아니다 (쓸 수 있는 %u 개) — 끔\n", v, (UINT64)n);
            return;
        }
        g_pin_core = c;
    } else if (iso_last >= 0 && n >= 1 && !(iso_last < 64 && (runreg_other_cores() >> iso_last & 1))) {                                /* §vcpu-isol — 격리 코어가 vCPU 의 자리 */
        g_pin_core = iso_last;
        serial_printf("[pin] 격리 코어 (isolated ∪ nohz_full) — vCPU 는 코어 %u · 장치 IRQ → 하우스키핑 %u 개 코어: %u 개 옮김\n",
                      (UINT64)iso_last, (UINT64)n, (UINT64)pin_steer_irqs(&g_pin_orig));
    } else {
        if (iso_last >= 0) for (last = -1, i = 0; i < CPU_SETSIZE; i++) if (CPU_ISSET(i, &g_pin_orig)) last = i;   /* §multi — 격리 코어는 다른 머신이 쓴다 */
        if (n < 3) { serial_printf("[pin] 쓸 수 있는 코어 %u 개 — 3 개 미만이라 고정 안 함\n", (UINT64)n); return; }
        g_pin_core = last;
        /* §multi — 다른 머신의 vCPU 가 이미 있는 코어는 피한다 (모두 «마지막 코어» 를 고르면 둘이 하나를 나눠 쓴다).  그 코어의 SMT 형제도
         * 되도록 피하고, 빈 코어가 없으면 고정하지 않는다 — 스케줄러가 나눈다. */
        const UINT64 used = runreg_other_cores();
        if (used) {
            cpu_set_t near; int c1 = -1, c2 = -1;
            CPU_ZERO(&near);
            for (i = 0; i < 64; i++) if (used >> i & 1) CPU_OR(&near, &near, &g_pin_sib[i]);
            for (i = 0; i < CPU_SETSIZE; i++) if (CPU_ISSET(i, &g_pin_orig) && !(i < 64 && (used >> i & 1))) { c2 = i; if (!CPU_ISSET(i, &near)) c1 = i; }
            if (n - __builtin_popcountll(used) < 2) {
                serial_printf("[pin] 다른 머신이 코어를 쓰고 있어 (%lx) 남는 코어가 없다 — 고정 안 함\n", used);
                g_pin_core = -1;
                pin_others_update();
                pin_keep();              /* §multi-cores — it gives way in the back all the same */
                return;
            }
            g_pin_core = c1 >= 0 ? c1 : c2;
        }
    }
    pin_others_update();
    CPU_ZERO(&vset); CPU_SET(g_pin_core, &vset);
    /* ★지킴이를 «먼저» 만든다 — 메인이 아직 전체 지정일 때 만들어야 지킴이가 vCPU 코어를 물려받지 않는다. */
    if (!pin_keep()) return;
    if (sched_setaffinity(0, sizeof vset, &vset) != 0) {
        serial_printf("[pin] vCPU 스레드 고정 실패 — 끔\n");
        g_pin_vcpu_tid = 0;
        return;
    }
    runreg_set_core(g_pin_core);
    serial_printf("[pin] vCPU 스레드 %u → 코어 %u · 나머지 스레드 → 코어 %u 개 (1 초마다 다시 적용)\n",
                  (UINT64)g_pin_vcpu_tid, (UINT64)g_pin_core, (UINT64)CPU_COUNT(&g_pin_others));
    pin_set_governor(g_pin_core);
    pin_sweep();
}

void host_vcpu_pin_release(void)
{
    if (!g_pin_vcpu_tid) return;
    if (g_pin_root) pin_nice(0, 0);
    sched_setaffinity(0, sizeof g_pin_orig, &g_pin_orig);   /* exec 이 이 지정을 새 이미지에 물려준다 */
}
