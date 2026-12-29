/*
 * trap.c — 통합 「조건 만족 → 행동」 (see trap.h, docs/debug/DESIGN-TRAP.md).
 *
 * TRAP= 를 한 번만 파싱해 무장 테이블에 넣고, trap_hit() 이 해당 조건의 무장
 * 항목을 훑어 발화한다.  행동은 새로 안 짜고 기존 인프라를 재사용한다:
 *   con  = ui_enter_console()          (BREAK_AT_RESUME 이 하던 것)
 *   snap = snapshot_save_debug()       (tsc 정지로 감싼다 — §deferred-snap 과 같은 이유)
 *   dump = debug_freeze_request(,FALSE)  freeze.c 번들(스냅샷+타임라인), 계속
 *   ring = blkring_anomaly(cond)         blkring 8MB 실행링 + 지연 스냅샷
 *   irq<N> = pic_inject_irq(N)          IRQ 선 N 을 한 번 세운다 (옛 JIT_INJECT_*; eip:…/irq0 이
 *          «그 명령 앞» 에 건다 — STI 그림자 경계 같은 정밀 타이밍 재현)
 *   exit = 엔진 실행 끝 (§exit) — jit_run 의 dispatch 루프를 끝내 제어를 vcpu 정책층에
 *          반납한다.  하이퍼바이저로 치면 VMRUN/VM_EXIT 반복 루프 자체를 break.  ★오늘은
 *          정책층이 없어 프로세스 종료로 발현(sdl 창닫기와 같은 _exit(0)).  나중에 정책층·
 *          독립 markverify 가 생기면 exit 는 «vcpu 로 반납» 이 되고 프로세스 종료는 한 소비처일
 *          뿐 — [[project_engines_belong_to_vcpu_policy_not_inside_an_engine]] 참조.
 */
#include "guest/debug/trap.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "tools/serial.h"
#include "tools/snapshot.h"
#include "tools/tsc.h"
#include "guest/debug/freeze.h"
#include "guest/debug/blkring.h"
#include "ui/ui.h"
#include "guest/pic/pic.h"         /* pic_inject_irq — irq<N> 액션 */

/* 비트마스크 — `/act1+act2` 로 조합(더블액션).  발화는 고정 순서(캡처→con→exit). */
typedef enum {
    ACT_CON  = 1u << 0,
    ACT_SNAP = 1u << 1,
    ACT_DUMP = 1u << 2,
    ACT_RING = 1u << 3,
    ACT_EXIT = 1u << 4,
    ACT_IRQ  = 1u << 5,   /* irq<N> — 선 번호는 항목의 irq 칸 */
    ACT_LOG  = 1u << 6,   /* log — 아무것도 안 한다 (감지·로그만; wwatch/rwatch 창을 «켜기만» 할 때) */
} trap_act_t;

typedef struct {
    trap_cond_t cond;
    UINT32      acts;     /* 액션 비트마스크(ACT_*) — 멀티액션 가능 */
    UINT32      p0, p1;   /* 조건 파라미터(조건별 의미; 무파라미터는 0) */
    UINT64      p2;       /* afterN / icount 등 큰 카운트 */
    UINT32      p3;       /* 넷째 (wwatch 의 nz) */
    UINT64      hits;     /* wwatch/rwatch — 이 스펙 창의 적중 수 */
    UINT8       irq;      /* ACT_IRQ 의 선 번호 */
    BOOLEAN     used;
    BOOLEAN     fired;    /* one-shot */
} trap_ent_t;

#define TRAP_MAX 8
static trap_ent_t g_traps[TRAP_MAX];
static int        g_ntraps;
static BOOLEAN    g_parsed;

static const struct { const char *name; trap_cond_t cond; } k_conds[] = {
    { "resume",  TRAP_RESUME  }, { "eip",     TRAP_EIP     },
    { "icount",  TRAP_ICOUNT  }, { "smi",     TRAP_SMI     },
    { "lfb",     TRAP_LFB     }, { "garbage", TRAP_GARBAGE },
    { "triple",  TRAP_TRIPLE  }, { "wedge",   TRAP_WEDGE   },
    { "prot",    TRAP_PROT    }, { "wwatch",  TRAP_WWATCH  },
    { "rwatch",  TRAP_RWATCH  }, { "fault",   TRAP_FAULT   },
    { "hwatch",  TRAP_HWATCH  }, { "hrwatch", TRAP_HRWATCH }, { "hexec", TRAP_HEXEC },
};
static const struct { const char *name; trap_act_t act; } k_acts[] = {
    { "con", ACT_CON }, { "snap", ACT_SNAP }, { "dump", ACT_DUMP },
    { "ring", ACT_RING }, { "exit", ACT_EXIT }, { "irq", ACT_IRQ },   /* irq 는 접두사 — irq<N> */
    { "log", ACT_LOG },
};

static const char *cond_name(trap_cond_t c) {
    for (unsigned i = 0; i < sizeof k_conds / sizeof k_conds[0]; i++)
        if (k_conds[i].cond == c) return k_conds[i].name;
    return "?";
}
/* 멀티액션 → "snap+ring" 처럼 조합 이름을 정적 버퍼에 짓는다(로그 전용, 비재진입). */
static const char *act_name(UINT32 acts) {
    static char buf[48];
    int k = 0;
    for (unsigned i = 0; i < sizeof k_acts / sizeof k_acts[0]; i++)
        if (acts & k_acts[i].act) {
            if (k) buf[k++] = '+';
            for (const char *p = k_acts[i].name; *p && k < (int)sizeof buf - 1; p++) buf[k++] = *p;
        }
    buf[k] = 0;
    return k ? buf : "?";
}

/* `/act1+act2+...` 를 비트마스크로.  s 는 제자리에서 잘린다(strtok).  빈/미상 → con.
 * `irq<N>`(0~15)만 인수를 갖는다 — 선 번호를 *irq 에 적는다. */
static UINT32 parse_action(char *s, UINT8 *irq) {
    UINT32 acts = 0;
    char *save = NULL;
    for (char *tok = strtok_r(s, "+", &save); tok; tok = strtok_r(NULL, "+", &save)) {
        UINT32 bit = 0;
        if (!strncmp(tok, "irq", 3) && tok[3]) {
            char *end = NULL;
            unsigned long n = strtoul(tok + 3, &end, 10);
            if (end && !*end && n < 16) { bit = ACT_IRQ; *irq = (UINT8)n; }
        } else
        for (unsigned i = 0; i < sizeof k_acts / sizeof k_acts[0]; i++)
            if (k_acts[i].act != ACT_IRQ && !strcmp(tok, k_acts[i].name)) { bit = k_acts[i].act; break; }
        if (!bit) serial_printf("[trap] 알 수 없는 action '%a' — 무시\n", tok);
        acts |= bit;
    }
    if (!acts) { serial_printf("[trap] action 없음/미상 — con 으로\n"); acts = ACT_CON; }
    return acts;
}

static void trap_parse_once(void) {
    g_parsed = TRUE;
    const char *env = getenv("TRAP");
    if (!env || !*env) return;

    /* 가변 복사 (경계 있음) — strtok_r 이 제자리에서 자른다. */
    static char buf[512];
    unsigned n = 0;
    for (; env[n] && n < sizeof buf - 1; n++) buf[n] = env[n];
    buf[n] = 0;

    char *save1 = NULL;
    for (char *spec = strtok_r(buf, ",", &save1); spec; spec = strtok_r(NULL, ",", &save1)) {
        if (g_ntraps >= TRAP_MAX) {
            serial_printf("[trap] 최대 %u 개 초과 — 나머지 무시\n", (UINT64)TRAP_MAX);
            break;
        }
        /* /action (기본 con; `+` 로 멀티액션 — 예: /snap+ring) */
        UINT32 acts = ACT_CON;
        UINT8  irq  = 0;
        char *slash = strchr(spec, '/');
        if (slash) { *slash = 0; acts = parse_action(slash + 1, &irq); }

        /* cond[:p0[:p1[:p2]]] */
        char *save2 = NULL;
        char *cname = strtok_r(spec, ":", &save2);
        if (!cname || !*cname) continue;
        trap_cond_t cond = TRAP_COND_MAX;
        for (unsigned i = 0; i < sizeof k_conds / sizeof k_conds[0]; i++)
            if (!strcmp(cname, k_conds[i].name)) { cond = k_conds[i].cond; break; }
        if (cond == TRAP_COND_MAX) {
            serial_printf("[trap] 알 수 없는 조건 '%a' — 건너뜀\n", cname);
            continue;
        }
        /* 숫자 파라미터.  진수는 조건·자리별: eip 의 cs:ip 는 «주소» 라 16진, afterN 은
         * 카운트라 10진; icount(N) 등 나머지는 base 0(0x=16, else 10). */
        UINT64 pv[4] = { 0, 0, 0, 0 };
        int pn = 0;
        BOOLEAN watch = (BOOLEAN)(cond == TRAP_WWATCH || cond == TRAP_RWATCH);
        BOOLEAN hw    = (BOOLEAN)(cond == TRAP_HWATCH || cond == TRAP_HRWATCH || cond == TRAP_HEXEC);
        for (char *p = strtok_r(NULL, ":", &save2); p && pn < 4;
             p = strtok_r(NULL, ":", &save2)) {
            if (cond == TRAP_FAULT && !strcmp(p, "fetch")) { pv[1] = 1; pn = 2; continue; }  /* fault:fetch → p1 */
            if (watch && !strcmp(p, "nz")) { pv[3] = 1; pn = 4; continue; }                  /* wwatch …:nz → p3 */
            int base = ((cond == TRAP_EIP && pn < 2) || cond == TRAP_FAULT || ((watch || hw) && pn == 0)) ? 16 : 0;
            pv[pn++] = strtoull(p, NULL, base);                        /* eip cs·ip · fault eip · watch 주소 = hex */
        }
        if (watch) {                                                   /* <lin>[:<len>[:<N>[:nz]]] */
            if (!pv[0]) {
                serial_printf("[trap] %a 는 주소가 필요하다 — %a:<lin>[:<len>[:<N>[:nz]]] — 건너뜀\n",
                              cname, cname);
                continue;
            }
            if (!pv[1]) pv[1] = 1;                                     /* 길이 기본 1 */
        }
        if (hw) {                                                      /* DR 규칙: 길이 1/2/4/8, 그 길이로 정렬 */
            if (cond == TRAP_HEXEC) { pv[2] = pv[1]; pv[1] = 1; }      /* hexec:<lin>[:<N>] */
            if (!pv[1]) pv[1] = 1;
            if (!pv[0] || (pv[1] != 1 && pv[1] != 2 && pv[1] != 4 && pv[1] != 8) || (pv[0] & (pv[1] - 1))) {
                serial_printf("[trap] %a:%lx:%lu — 주소 필요·길이 1/2/4/8·그 길이로 정렬 — 건너뜀\n",
                              cname, pv[0], pv[1]);
                continue;
            }
        }

        trap_ent_t *t = &g_traps[g_ntraps++];
        t->cond = cond; t->acts = acts; t->irq = irq;
        t->p0 = (UINT32)pv[0]; t->p1 = (UINT32)pv[1]; t->p2 = pv[2]; t->p3 = (UINT32)pv[3]; t->hits = 0;
        /* icount 의 N 은 유일 파라미터(pv[0])이자 64-bit 목표 gcount → p2 로.  eip 의
         * afterN 게이트는 3번째(pv[2])라 그대로 p2. (gcount 스케줄러는 p2 를 읽는다.) */
        if (cond == TRAP_ICOUNT) t->p2 = pv[0];
        t->used = TRUE; t->fired = FALSE;
        serial_printf("[trap] 무장: %a/%a  p=%x,%x,%x\n",
                      cond_name(cond), act_name(acts),
                      (UINT64)t->p0, (UINT64)t->p1, t->p2);
    }
}

/* 멀티액션 발화.  고정 순서: 캡처(snap→ring→dump) → irq → con → exit(마지막).  캡처가
 * irq 앞인 것은 «주입 전» 상태를 뜨기 위해서다.  ★exit 만 실행 루프를 끝낸다(§exit). */
static void trap_do(const trap_ent_t *t) {
    UINT32 acts = t->acts;
    if (acts & ACT_SNAP) { tsc_pause_begin(); (void)snapshot_save_debug(); tsc_pause_end(); }
    if (acts & ACT_RING) blkring_anomaly(cond_name(t->cond));  /* 8MB 실행링 + 지연 스냅샷 */
    if (acts & ACT_DUMP) debug_freeze_request("trap", FALSE);  /* freeze 번들(스냅샷+타임라인), 계속 */
    if (acts & ACT_IRQ) {
        pic_inject_irq(t->irq);
        serial_printf("[trap] irq%u 주입\n", (UINT64)t->irq);
    }
    if (acts & ACT_CON)  ui_enter_console();
    if (acts & ACT_EXIT) {
        /* §exit — 엔진 실행 끝.  오늘은 정책층이 없어 프로세스 종료로 발현한다
         * (sdl 창닫기와 같은 _exit(0)).  ★미래: jit_run 을 종단 사유로 리턴시켜
         *  vcpu 정책층에 반납 — 그땐 이 줄이 «정책 반납» 으로 바뀐다.
         *  [[project_engines_belong_to_vcpu_policy_not_inside_an_engine]] */
        serial_printf("[trap] exit — 엔진 실행 끝 (오늘: 프로세스 종료)\n");
        fflush(stdout);
        _exit(0);
    }
}

/* 조건별 파라미터 매칭.  아직 결선 안 된 조건은 «무장되면 즉시 발화» 로 둔다
 * (현재 결선된 조건은 resume — 무파라미터라 항상 일치). */
static BOOLEAN trap_match(const trap_ent_t *t, UINT32 a, UINT32 b) {
    switch (t->cond) {
    case TRAP_SMI:                                 /* smi:N / lfb:N — a=현재 카운트, N 번째에 발화 */
    case TRAP_LFB:  return t->p0 == 0 || t->p0 == a;   /* 파라미터 없으면 첫 발생(one-shot) */
    case TRAP_FAULT:                               /* a=폴트 EIP, b=fetch 서명 */
        if (t->p1) return b != 0;                  /* fault:fetch */
        return t->p0 == 0 || t->p0 == a;           /* fault (첫 폴트) · fault:<eip> */
    default:        return TRUE;                   /* resume/garbage/triple/wedge/prot: 무파라미터 */
    }
}

/* ---- wwatch/rwatch 창 (trap.h) — 창은 스펙마다, 적중 수도 스펙마다.  wwatch.c 가 외곽 범위로
 * 먼저 거르고(핫패스 비교 하나), 걸리면 여기서 스펙별로 정밀하게 본다. */
static BOOLEAN watch_hits_spec(const trap_ent_t *t, trap_cond_t cond, UINT32 lin, UINT32 w) {
    return t->used && t->cond == cond && lin < t->p0 + t->p1 && lin + w > t->p0;
}
UINT32 trap_watch_window(trap_cond_t cond, UINT32 *lo) {
    if (!g_parsed) trap_parse_once();
    UINT32 l = 0xFFFFFFFFu, h = 0;
    for (int i = 0; i < g_ntraps; i++) {
        const trap_ent_t *t = &g_traps[i];
        if (!t->used || t->cond != cond) continue;
        if (t->p0 < l) l = t->p0;
        if (t->p0 + t->p1 > h) h = t->p0 + t->p1;
    }
    *lo = h ? l : 0;
    return h;
}
int trap_watch_count(trap_cond_t cond, UINT32 lin, UINT32 w) {
    int n = 0;
    for (int i = 0; i < g_ntraps; i++)
        if (watch_hits_spec(&g_traps[i], cond, lin, w)) { g_traps[i].hits++; n++; }
    return n;
}
void trap_watch_fire(trap_cond_t cond, UINT32 lin, UINT32 w, BOOLEAN nz) {
    for (int i = 0; i < g_ntraps; i++) {
        trap_ent_t *t = &g_traps[i];
        if (t->fired || !watch_hits_spec(t, cond, lin, w)) continue;
        if (t->p3 && !nz) continue;                         /* nz 요구인데 값 0 */
        if (t->p2 && t->hits != t->p2) continue;            /* N 번째만 (0 = 첫 일치) */
        t->fired = TRUE;
        serial_printf("[trap] 발화: %a:%x/%a (이 창 적중 #%lu)\n",
                      cond_name(cond), (UINT64)t->p0, act_name(t->acts), t->hits);
        trap_do(t);
    }
}

/* ---- HV 축 DR 트랩 (trap.h) */
int trap_hw_list(trap_hw_t *out, int max) {
    if (!g_parsed) trap_parse_once();
    int n = 0;
    for (int i = 0; i < g_ntraps && n < max; i++) {
        const trap_ent_t *t = &g_traps[i];
        if (!t->used) continue;
        UINT8 rw = t->cond == TRAP_HEXEC ? 0 : t->cond == TRAP_HWATCH ? 1 : t->cond == TRAP_HRWATCH ? 3 : 0xFF;
        if (rw == 0xFF) continue;
        out[n].lin = t->p0; out[n].len = (UINT8)t->p1; out[n].rw = rw; out[n].idx = i; n++;
    }
    return n;
}
void trap_hw_fire(int idx) {
    if (idx < 0 || idx >= g_ntraps) return;
    trap_ent_t *t = &g_traps[idx];
    t->hits++;
    if (t->fired || (t->p2 && t->hits != t->p2)) return;       /* N 번째만 (0 = 첫 적중) */
    t->fired = TRUE;
    serial_printf("[trap] 발화: %a:%x/%a (적중 #%lu)\n", cond_name(t->cond), (UINT64)t->p0,
                  act_name(t->acts), t->hits);
    trap_do(t);
}

/* ---- fault 지목 조회 (trap.h) — 로그 필터도 이것을 본다.  one-shot 뒤에도 필터는 남는다. */
BOOLEAN trap_fault_any(void) {
    if (!g_parsed) trap_parse_once();
    for (int i = 0; i < g_ntraps; i++) if (g_traps[i].used && g_traps[i].cond == TRAP_FAULT) return TRUE;
    return FALSE;
}
BOOLEAN trap_fault_fetch(void) {
    if (!g_parsed) trap_parse_once();
    for (int i = 0; i < g_ntraps; i++)
        if (g_traps[i].used && g_traps[i].cond == TRAP_FAULT && g_traps[i].p1) return TRUE;
    return FALSE;
}
BOOLEAN trap_fault_has_eip(void) {
    if (!g_parsed) trap_parse_once();
    for (int i = 0; i < g_ntraps; i++)
        if (g_traps[i].used && g_traps[i].cond == TRAP_FAULT && !g_traps[i].p1 && g_traps[i].p0) return TRUE;
    return FALSE;
}
BOOLEAN trap_fault_eip_selected(UINT32 eip) {
    if (!trap_fault_has_eip()) return TRUE;
    for (int i = 0; i < g_ntraps; i++)
        if (g_traps[i].used && g_traps[i].cond == TRAP_FAULT && !g_traps[i].p1 && g_traps[i].p0 == eip) return TRUE;
    return FALSE;
}

/* ---- gcount 스케줄러 (icount) — 설계 DESIGN-TRAP §5 -------------------------
 * icount 이벤트를 gcount 오름차순 큐에 담고 커서로 훑는다.  run.c 의 단일 예산
 * 브릿지가 budget=0 마다 fire_due 를 불러 커서의 due 를 발화한다 (검색 없이 결정적). */
enum { GQ_ICOUNT, GQ_BISECT, GQ_EIP_ARM };     /* gcount 이벤트 종류 */
typedef struct { UINT64 gc; int kind; int idx; } gq_t;  /* idx = g_traps 인덱스(icount·eip-arm), bisect 는 미사용 */
static gq_t    g_gq[TRAP_MAX + 1];             /* +1 = bisect 슬롯 */
static int     g_gq_n;
static int     g_gq_cursor;
static BOOLEAN g_gq_built;
static UINT64  g_bisect_gc;                    /* JIT_BUDGET 목표 (0 = 없음) — 큐에 이벤트로 흡수 */

/* 블록 링의 소비자인가 — `ring` 액션은 링을, `dump` 액션은 freeze 번들의 _BLK.BIN 을
 * 뜬다.  하나라도 무장돼 있으면 링을 켜야 한다 (blkring_init_env, gcount 와 같은 모델). */
BOOLEAN trap_wants_blkring(void)
{
    if (!g_parsed) trap_parse_once();
    for (int i = 0; i < g_ntraps; i++)
        if (g_traps[i].used && (g_traps[i].acts & (ACT_RING | ACT_DUMP))) return TRUE;
    return FALSE;
}

/* run.c jit_set_budget 가 bisect 목표를 등록한다 (큐 재구성 유도).  이래서 icount 와
 * bisect 가 «한 큐·한 브릿지» 로 병합된다 — 둘 다 넣어도 min 부터 순서대로 발화. */
void trap_gcount_set_bisect(UINT64 n) { g_bisect_gc = n; g_gq_built = FALSE; }

static void trap_gcount_build(void) {
    if (g_gq_built) return;
    g_gq_built = TRUE;
    g_gq_n = 0; g_gq_cursor = 0;
    if (!g_parsed) trap_parse_once();
    for (int i = 0; i < g_ntraps; i++) {
        if (!g_traps[i].used) continue;
        if (g_traps[i].cond == TRAP_ICOUNT && g_traps[i].p2 > 0)
            { g_gq[g_gq_n].gc = g_traps[i].p2; g_gq[g_gq_n].kind = GQ_ICOUNT; g_gq[g_gq_n].idx = i; g_gq_n++; }
        else if (g_traps[i].cond == TRAP_EIP && g_traps[i].p2 > 0)   /* after>0 → gcount=after 에 eip 무장 */
            { g_gq[g_gq_n].gc = g_traps[i].p2; g_gq[g_gq_n].kind = GQ_EIP_ARM; g_gq[g_gq_n].idx = i; g_gq_n++; }
    }
    if (g_bisect_gc) { g_gq[g_gq_n].gc = g_bisect_gc; g_gq[g_gq_n].kind = GQ_BISECT; g_gq[g_gq_n].idx = -1; g_gq_n++; }
    for (int a = 1; a < g_gq_n; a++) {            /* 삽입정렬 gc 오름차순 */
        gq_t k = g_gq[a]; int b = a - 1;
        while (b >= 0 && g_gq[b].gc > k.gc) { g_gq[b+1] = g_gq[b]; b--; }
        g_gq[b+1] = k;
    }
}

BOOLEAN trap_gcount_armed(void) { trap_gcount_build(); return g_gq_n > 0; }

UINT64 trap_gcount_first(void) {
    trap_gcount_build();
    return g_gq_n ? g_gq[0].gc : 0;
}

UINT64 trap_gcount_pending(void) {
    trap_gcount_build();
    return (g_gq_cursor < g_gq_n) ? g_gq[g_gq_cursor].gc : 0;
}

/* cur(=현재 gcount)의 due 이벤트를 다 발화.  *bisect_due = bisect 이벤트가 걸림(호출처가
 * perm-HV 핸드오프로 끊는다).  *stop = 정지 행동(con).  반환 = 다음 목표(0=없음). */
UINT64 trap_gcount_fire_due(UINT64 cur, BOOLEAN *stop, BOOLEAN *bisect_due) {
    *stop = FALSE; *bisect_due = FALSE;
    while (g_gq_cursor < g_gq_n && g_gq[g_gq_cursor].gc == cur) {
        gq_t *q = &g_gq[g_gq_cursor];
        if (q->kind == GQ_BISECT) {               /* bisect: perm-HV 는 꼬리(§jit-budget)가 */
            *bisect_due = TRUE;
            serial_printf("[trap] 발화: bisect@%x (perm-HV)\n", cur);
        } else if (q->kind == GQ_EIP_ARM) {       /* after 게이트 도달 → eip 브릿지 무장(0=armed) */
            g_trap_eip_arm[q->idx] = 0;
            serial_printf("[trap] eip 무장 (after gcount>=%x 도달): idx=%u\n", cur, (UINT64)q->idx);
        } else {                                  /* GQ_ICOUNT */
            trap_ent_t *t = &g_traps[q->idx];
            if (!t->fired) {
                t->fired = TRUE;
                serial_printf("[trap] 발화: icount:%x/%a\n", cur, act_name(t->acts));
                if (t->acts & ACT_CON) *stop = TRUE;
                trap_do(t);
            }
        }
        g_gq_cursor++;
    }
    return (g_gq_cursor < g_gq_n) ? g_gq[g_gq_cursor].gc : 0;  /* 0 = 더 없음 */
}

/* ---- eip (ip 트랩) — 번역시점 전용 브릿지 (설계 DESIGN-TRAP §5) ------------
 * JIT 이 타깃 cs:ip 명령을 번역할 때 그 자리에 전용 브릿지를 심는다(jit.c).  브릿지는
 * g_trap_eip_arm[idx] 를 jrcxz 로 검사 — 무장이면 그 명령 «직전» 에 side-exit 하며
 * g_trap_eip_idx=idx 를 적는다(run.c jit_budget_hit 가 받아 발화).  one-shot: 발화 후
 * arm 을 0 으로.  after 게이트(gcount≥after)는 다음 단계(현재 after==0 = 즉시 무장). */
UINT32 g_trap_eip_arm[TRAP_MAX];   /* 브릿지가 &g_trap_eip_arm[idx] 를 구워 검사 */
static BOOLEAN g_eip_built;

static void trap_eip_build(void) {
    if (g_eip_built) return;
    g_eip_built = TRUE;
    if (!g_parsed) trap_parse_once();
    /* ★arm 플래그는 «0 = 무장» (브릿지가 플래그-불변 jrcxz 로 검사; jit.c).  기본은 1(비무장). */
    for (int i = 0; i < TRAP_MAX; i++) g_trap_eip_arm[i] = 1u;
    for (int i = 0; i < g_ntraps; i++)
        if (g_traps[i].used && g_traps[i].cond == TRAP_EIP)
            g_trap_eip_arm[i] = (g_traps[i].p2 == 0) ? 0u : 1u;   /* after==0 → 즉시 무장(0) */
}

BOOLEAN trap_eip_any(void) {
    trap_eip_build();
    for (int i = 0; i < g_ntraps; i++)
        if (g_traps[i].used && g_traps[i].cond == TRAP_EIP) return TRUE;
    return FALSE;
}

/* 이 cs:ip 를 겨냥한 eip 트랩의 g_traps[] 인덱스 (브릿지 배치용; arm 무관). 없으면 -1. */
int trap_eip_at(UINT16 cs, UINT32 ip) {
    trap_eip_build();
    for (int i = 0; i < g_ntraps; i++) {
        trap_ent_t *t = &g_traps[i];
        if (t->used && t->cond == TRAP_EIP && !t->fired &&
            (UINT16)t->p0 == cs && t->p1 == ip) return i;
    }
    return -1;
}

/* 브릿지 발화 후 run.c 가 부른다: 행동 발화 + one-shot 해제. 반환=정지(con). */
BOOLEAN trap_eip_fire(int idx) {
    if (idx < 0 || idx >= g_ntraps) return FALSE;
    trap_ent_t *t = &g_traps[idx];
    g_trap_eip_arm[idx] = 1;                 /* one-shot 해제 (1 = 비무장) */
    if (t->fired) return FALSE;
    t->fired = TRUE;
    serial_printf("[trap] 발화: eip:%x:%x/%a\n", (UINT64)(UINT16)t->p0, (UINT64)t->p1, act_name(t->acts));
    trap_do(t);
    return (t->acts & ACT_CON) != 0;
}

void trap_hit(trap_cond_t cond, UINT32 a, UINT32 b) {
    if (!g_parsed) trap_parse_once();
    if (!g_ntraps) return;
    for (int i = 0; i < g_ntraps; i++) {
        trap_ent_t *t = &g_traps[i];
        if (!t->used || t->fired || t->cond != cond) continue;
        if (!trap_match(t, a, b)) continue;
        t->fired = TRUE;
        serial_printf("[trap] 발화: %a/%a\n", cond_name(cond), act_name(t->acts));
        trap_do(t);
    }
}
