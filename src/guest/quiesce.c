/*
 * quiesce.c — 정숙 ack 게이트.  규약과 근거는 quiesce.h 를 읽을 것.
 *
 * 구조는 쓰기-우선 rwlock 이지만 pthread_rwlock 을 쓰지 않는다:
 *   - glibc 기본은 읽기 우선이라 워커가 끊임없이 들어오면 정지자가 굶는다.
 *     (PREFER_WRITER_NONRECURSIVE_NP 는 그 대가로 **재진입이 곧 데드락**이다.)
 *   - 우리는 재진입이 정상 경로다 — audio_tick 안에서 cdda_render 가 또 감싼다.
 * 그래서 mutex + condvar + **스레드별 깊이**로 직접 만든다.  둘 다 얻는다:
 * 정지 요청이 서면 새 진입은 즉시 막히고(굶지 않는다), 이미 들어온 스레드의
 * 재진입은 공짜다(막히지 않는다 — 막으면 자기 자신을 기다린다).
 */
#include "tools/selfcheck.h"
#include "guest/quiesce.h"
#include "tools/tsc.h"
#include "tools/serial.h"

#include <pthread.h>

static pthread_mutex_t q_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  q_cv  = PTHREAD_COND_INITIALIZER;

static int q_inside;        /* 구간 안에 있는 «스레드» 수 (재진입은 안 센다) */
static int q_want_pause;    /* 정지 요청이 서 있다 */

/* 스레드별 재진입 깊이.  0 → 1 전이만 게이트를 통과한다. */
static __thread int q_depth;

UINT64 g_quiesce_count, g_quiesce_holdoffs, g_quiesce_wait_max_us;

void guest_dev_enter(void)
{
    if (q_depth++) return;                  /* 재진입 — 이미 통과한 스레드 */

    pthread_mutex_lock(&q_mtx);
    if (q_want_pause) {
        g_quiesce_holdoffs++;               /* ★구멍이 실재했다는 증거 */
        while (q_want_pause)
            pthread_cond_wait(&q_cv, &q_mtx);
    }
    q_inside++;
    pthread_mutex_unlock(&q_mtx);
}

void guest_dev_leave(void)
{
    if (--q_depth) return;                  /* 아직 바깥 구간이 남아 있다 */

    pthread_mutex_lock(&q_mtx);
    if (--q_inside == 0)
        pthread_cond_broadcast(&q_cv);      /* 마지막 하나가 나갔다 = ack */
    pthread_mutex_unlock(&q_mtx);
}

/* 정지자 쪽도 refcount 다 — 자가검사는 save→load→save 를 «한 순간» 으로 묶어야
 * 하므로 바깥에서 한 번, 안쪽 save/load 가 또 한 번 부른다. */
static int    q_pause_depth;
static UINT64 q_held_at_begin;   /* 이번 정지 창의 holdoff 기준점 */
static UINT64 q_wait_this_us;    /* 이번 정지 창의 ack 대기 */

void guest_quiesce_begin(void)
{
    /* ★자기 자신을 기다리는 경우를 하드 실패 대신 «큰 소리로 완화» 한다.
     * 워커 구간 «안» 에서 정지를 요청하면 q_inside 가 0 이 될 수 없어 영원히
     * 멈춘다.  이 프로토콜의 전제는 「정지자 = vCPU, vCPU 는 워커 구간을 안
     * 쓴다」이고, 그게 깨졌다면 그건 설계 위반이지 런타임에 견딜 일이 아니다 —
     * 다만 «행» 은 «틀린 스냅샷» 보다도 나쁘게 보이므로, 멈추는 대신 정숙 없이
     * 진행하고 한 줄 남긴다. */
    if (q_depth > 0) {
        static int shouted;
        if (!shouted) {
            shouted = 1;
            serial_print("[quiesce] ★BUG: 워커 구간 안에서 정지를 요청했다 — "
                         "이 스냅샷은 정숙 없이 뜬다 (guest/quiesce.h 규약 위반)\n");
        }
        return;
    }

    UINT64 t0 = tsc_rdtsc();

    pthread_mutex_lock(&q_mtx);
    if (q_pause_depth++ == 0) {
        q_held_at_begin = g_quiesce_holdoffs;
        q_want_pause = 1;                   /* 새 진입을 막는다 */
        while (q_inside)                    /* 이미 들어온 것들이 «끝나기» 를 기다린다 */
            pthread_cond_wait(&q_cv, &q_mtx);
    }
    pthread_mutex_unlock(&q_mtx);

    g_quiesce_count++;
    if (tsc_per_us) {
        UINT64 w = (tsc_rdtsc() - t0) / tsc_per_us;
        q_wait_this_us = w;
        if (w > g_quiesce_wait_max_us) g_quiesce_wait_max_us = w;
    }
}

void guest_quiesce_end(void)
{
    if (q_depth > 0) return;                /* begin 이 완화된 경우와 짝 */
    pthread_mutex_lock(&q_mtx);
    int done = 0;
    if (q_pause_depth && --q_pause_depth == 0) {
        q_want_pause = 0;
        pthread_cond_broadcast(&q_cv);
        done = 1;
    }
    pthread_mutex_unlock(&q_mtx);

    /* ★가장 바깥 정지가 풀릴 때 한 줄.  **holdoffs 가 0 이 아니라는 것이
     * 「구멍이 실재했다」의 증거**다 — 그 순간 워커가 저장 중인 게스트 장치를
     * 만지려다 막혔다는 뜻이고, 게이트가 없었다면 그냥 만졌을 것이다.
     * 스냅샷은 드문 사건이라 매번 찍어도 로그가 안 는다. */
    if (done && selfcheck_on()) {   /* §selfcheck — 줄만 게이트, 정숙 자체는 항상 */
        UINT64 held = g_quiesce_holdoffs - q_held_at_begin;
        serial_printf("[quiesce] 정숙 해제 — 이번 창에서 막은 워커 진입 %d 회, "
                      "ack 대기 %d us (누적 정지 %d 회)\n",
                      (INT64)held, (INT64)q_wait_this_us, (INT64)g_quiesce_count);
    }
}
