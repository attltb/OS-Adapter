#ifndef GUEST_DEBUG_TRAP_H
#define GUEST_DEBUG_TRAP_H

#include <efi.h>

/*
 * trap — 통합 「조건 만족 → 행동」.  설계·규약: docs/debug/DESIGN-TRAP.md
 *
 * 환경변수 하나가 트랩 리스트를 담는다:
 *     TRAP=<cond>[:<params>][/<action>][,<cond>...]
 *     action 기본 = con (콘솔; 상위집합이라 안전).  con | snap | dump | ring | irq<N> | log | exit
 *       con  콘솔 진입 · snap 순수 스냅샷 · dump freeze 번들(스냅샷+타임라인, 계속)
 *       ring blkring 8MB 실행링 + 지연 스냅샷 · exit 엔진 실행 끝(jit_run 리턴)
 *            — 하이퍼바이저로 치면 VMRUN/VM_EXIT 루프 자체를 끝냄.  오늘은 정책층이
 *            없어 프로세스 종료로 발현(§exit; DESIGN-TRAP).  나머지 넷은 «발화 후 재개».
 *
 * 조건이 성립한 자리에서 trap_hit() 을 한 줄 부른다.  무장 안 됐으면 즉시 반환
 * (핫패스 비용 ≈ 0 — 파싱-여부 플래그 하나 검사).  발화는 항목별 one-shot.
 *
 * ★조건별 착수는 단계적이다(설계 §5).  이 헤더의 열거는 계획된 전체 집합이고,
 * 그중 호출부가 실제로 trap_hit() 을 부르는 조건만 발화한다.  아직 결선 안 된
 * 조건을 TRAP= 에 넣으면 무장 로그만 뜨고 발화하지 않는다.
 *   · resume  — 착지 완료
 *   · eip/icount — 명령 경계 정지는 JIT 링커가 조건별 특화 브릿지를 달아야 함
 *                  (실행기 C 의 gcount 만으로는 불가) — 별도 설계 후 착수
 */

typedef enum {
    TRAP_RESUME = 0,   /* 스냅샷 로드 완료, 첫 명령 전 */
    TRAP_EIP,          /* cs:ip 도달 (+ afterN gcount) */
    TRAP_ICOUNT,       /* N 번째 게스트 명령 */
    TRAP_SMI,          /* N 번째 SMI# */
    TRAP_LFB,          /* N 번째 LFB 리맵 */
    TRAP_GARBAGE,      /* 실행 폭주 감지 (real/V86 가 IVT/BDA·0-슬레드 실행) */
    /* ── 블록-링 이상 계열 (각각 별개 종류; 옛 catch-all `pic` 대체) ── */
    TRAP_TRIPLE,       /* 삼중폴트 */
    TRAP_WEDGE,        /* 전진 없음 (행 감지 워치독) */
    TRAP_PROT,         /* 렌더 스레드가 본 보호이상 */
    TRAP_WWATCH,       /* 워치 창 쓰기 — wwatch:<lin>[:<len>[:<N>[:nz]]] */
    TRAP_RWATCH,       /* 워치 창 읽기 — rwatch:<lin>[:<len>[:<N>]] */
    TRAP_FAULT,        /* PM(비 V86) 하드웨어 폴트 배달 — fault · fault:<eip> · fault:fetch */
    /* ── HV 축 하드웨어 디버그 레지스터 (KVM_SET_GUEST_DEBUG; DR0·DR1·DR3 — DR2 는 리프 묶기) ── */
    TRAP_HWATCH,       /* 쓰기 — hwatch:<lin>[:<len 1|2|4|8>[:<N>]] (정렬 필요) */
    TRAP_HRWATCH,      /* 읽기+쓰기 — hrwatch:<lin>[:<len>[:<N>]] (DR 에 «읽기만» 은 없다) */
    TRAP_HEXEC,        /* 실행 — hexec:<lin>[:<N>] (선형 주소) */
    TRAP_COND_MAX
} trap_cond_t;

/*
 * 조건이 성립한 자리에서 부른다.  a/b = 조건별 좌표(무파라미터 조건은 0).
 * 매칭·발화·one-shot 은 안에서 처리한다.
 */
void trap_hit(trap_cond_t cond, UINT32 a, UINT32 b);

/* 무파라미터 조건(resume/garbage/triple/wedge/prot)용 편의. */
static inline void trap_event(trap_cond_t cond) { trap_hit(cond, 0, 0); }

/*
 * gcount 스케줄러 (icount 조건; 설계 DESIGN-TRAP §5).  «명령 경계 정지» 는 실행기
 * C 로는 못 하고 JIT 의 단일 예산 브릿지(run.c §xcount)를 타야 한다.  run.c 가
 * budget=0 마다 이 셋을 부른다:
 *   trap_gcount_armed()  — icount 이벤트가 하나라도 있나 (부팅 시 예산 브릿지 무장 판단)
 *   trap_gcount_first()  — 첫 목표 gcount (초기 예산 = 여기까지)
 *   trap_gcount_fire_due(cur,&stop) — 현재 gcount(=cur)의 due 이벤트 다 발화, 커서 전진,
 *       다음 목표 gcount 반환(0 = 더 없음).  *stop = 정지 행동(con) 발화됨.
 */
BOOLEAN trap_wants_blkring(void);   /* ring·dump 액션이 무장돼 있나 — 블록 링의 소비자 */

/*
 * fault 조건 — «지목한 폴트» 의 유일한 출처 (옛 JIT_PF0_EIP · JIT_PF0_FETCH).  행동을 정할 뿐 아니라
 * [PMFAULT] 로그(JIT_PMFAULT_LOG)도 이 지목으로 좁힌다 — 같은 지점을 두 곳에 적지 않는다.
 *   trap_fault_any()           — fault 스펙이 하나라도 있나 (배달 경로가 좌표를 셈할지)
 *   trap_fault_fetch()         — fault:fetch 가 있나 (fetch 폴트 서명: #PF · cr2 == CS.base+EIP)
 *   trap_fault_has_eip()       — fault:<eip> 가 하나라도 있나
 *   trap_fault_eip_selected(e) — e 가 지목됐나 (eip 스펙이 없으면 TRUE = 필터 없음)
 * 발화 자체는 trap_hit(TRAP_FAULT, eip, is_fetch).  무장 여부와 무관하게 필터는 남는다(one-shot 후에도).
 */
/*
 * wwatch/rwatch 창 — `TRAP=wwatch:<lin>[:<len>[:<N>[:nz]]]/<act>` (읽기는 rwatch, nz 없음).  창·적중 수는
 * 스펙마다.  `log` 액션 = 감지·로그만.  (옛 JIT_WWATCH_LIN/LEN/MAX · JIT_RWATCH_* 흡수, 로그 상한 64 고정)
 *   trap_watch_window(cond,&lo) — 모든 창의 외곽 [lo,hi) (hi 0 = 무장 없음) — 핫패스 거르개
 *   trap_watch_count(cond,lin,w) — 걸친 스펙 수 (각 스펙 적중 수를 올린다; 0 = 외곽만 걸렸다)
 *   trap_watch_fire(cond,lin,w,nz) — 로그 «뒤» 에 부른다: N 번째·nz 가 맞는 스펙을 발화
 */
UINT32  trap_watch_window(trap_cond_t cond, UINT32 *lo);
int     trap_watch_count(trap_cond_t cond, UINT32 lin, UINT32 w);
void    trap_watch_fire(trap_cond_t cond, UINT32 lin, UINT32 w, BOOLEAN nz);
/*
 * HV 축 DR 트랩 — JIT 의 wwatch/eip 와 별개 축(KVM 이 네이티브로 도는 구간: 갭 VM 스텝·JIT_BUDGET 핸드오프
 * 뒤·CPU=HV_ONLY).  옛 KVM_WATCH* 흡수.  적중은 늘 로그(창 전체 200 건 뒤 해제), 행동은 TRAP.
 *   trap_hw_list(out,max) — 무장된 HV 스펙 (rw: 0 실행 · 1 쓰기 · 3 읽기+쓰기)
 *   trap_hw_fire(idx)     — 그 스펙의 적중 수를 올리고 N 이 맞으면 발화
 */
typedef struct { UINT64 lin; UINT8 len; UINT8 rw; int idx; } trap_hw_t;
int     trap_hw_list(trap_hw_t *out, int max);
void    trap_hw_fire(int idx);
BOOLEAN trap_fault_any(void);
BOOLEAN trap_fault_fetch(void);
BOOLEAN trap_fault_has_eip(void);
BOOLEAN trap_fault_eip_selected(UINT32 eip);
BOOLEAN trap_gcount_armed(void);
UINT64  trap_gcount_first(void);
UINT64  trap_gcount_pending(void);   /* 아직 안 발화한 다음 목표 (0 = 없음) — 재생 큐와 합칠 때 */
UINT64  trap_gcount_fire_due(UINT64 cur, BOOLEAN *stop, BOOLEAN *bisect_due);
/* JIT_BUDGET(bisect/perm-HV) 목표를 같은 큐에 이벤트로 흡수 — run.c jit_set_budget 가 등록. */
void    trap_gcount_set_bisect(UINT64 n);

/*
 * eip (ip 트랩) — 번역시점 전용 브릿지 (설계 DESIGN-TRAP §5).  JIT 이 타깃 cs:ip
 * 명령을 번역할 때 그 자리에 브릿지를 심어 그 명령 «직전» 에 발화한다.
 *   trap_eip_any()      — eip 이벤트가 하나라도 있나 (jit 이 per-명령 검사 켤지 판단)
 *   trap_eip_at(cs,ip)  — 이 cs:ip 를 겨냥한 eip 의 g_traps[] 인덱스 (브릿지 배치용), 없으면 -1
 *   trap_eip_fire(idx)  — 브릿지 발화 후 run.c 가 부른다: 행동 발화 + one-shot, 반환=정지
 * g_trap_eip_arm[idx] = 런타임 무장 플래그(브릿지가 jrcxz 로 검사; one-shot 후 0).
 */
extern UINT32 g_trap_eip_arm[];
BOOLEAN trap_eip_any(void);
int     trap_eip_at(UINT16 cs, UINT32 ip);
BOOLEAN trap_eip_fire(int idx);

#endif /* GUEST_DEBUG_TRAP_H */
