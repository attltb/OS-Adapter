#ifndef GUEST_QUIESCE_H
#define GUEST_QUIESCE_H

#include <efi.h>

/*
 * quiesce.h — 「정지는 «요청» 이 아니라 «확인» 이어야 한다」
 *             (DESIGN-GUEST-TIMER §1.1 ②, §1.7-2)
 *
 * 스냅샷은 **기계 하나의 사진**이다.  그런데 게스트를 멈춰도 워커는 안 멈춘다:
 * `audio_tick` 과 `present_tick` 은 HOST 클럭 도메인이라 게스트 일시정지 중에도
 * 계속 돌고(그게 설계 의도다 — UI 는 살아 있어야 한다), 그 콜백들이 만지는 것이
 * 하필 **게스트 장치 상태**다 (SB16 · 8237 · OPL3 · cdda · i8042 · VGA · PIC).
 *
 * vCPU 쪽 절반은 이미 닫혀 있다 — 스냅샷은 요청자가 큐에 넣고 **vCPU 가 자기
 * 안전점에서 직접** 수행하므로 게스트는 정의상 정지 상태다(`snapshot.c` 의
 * 지연 op 주석).  비어 있던 절반이 이것이다: `snapshot.c` 가 스스로 그 게이트를
 * *"ADVISORY 하고 un-acknowledged"* 라고 적어 두었다.
 *
 * ★**장치별 락만으로는 부족하다.**  SB16 과 8237 은 «쌍» 이다(DSP 상태 ↔ DMA
 * 채널 위치).  각자 락을 잡아도 저장이 SB16 을 시각 T1 에, 8237 을 T2 에 읽으면
 * 교환 이미지 «안에서» 둘이 어긋난다 — 한 번도 존재한 적 없는 기계다.  사진이
 * 되려면 **전체가 같은 순간**이어야 하고, 그건 「요청 → 정숙 ack → 그때부터」
 * 라야 나온다.  P2 가 PIC 하나에 대해 락으로 닫은 구멍의 일반형이다.
 *
 * 규약
 * ----
 *   워커  : 게스트 장치 상태를 만지는 구간을 guest_dev_enter/leave 로 감싼다.
 *           재진입은 공짜다(스레드별 깊이) — audio_tick 안에서 cdda_render 가
 *           또 감싸도 된다.
 *   정지자: guest_quiesce_begin() 이 돌아오면 **아무 워커도 구간 «안» 에 없고,
 *           풀릴 때까지 아무도 못 들어온다**.  그것이 ack 다.
 *
 * ★정지자는 자기가 구간 «안» 에 있으면 안 된다(자기 자신을 기다린다).  호출자는
 * vCPU 스레드이고 vCPU 는 워커 구간을 안 쓴다 — 그 전제가 깨지면 여기서 멈춘다.
 * ★§0.4-1 과 맞물린다: **이미 나간 발화는 «끝나야» 정지로 친다.**  그래서 느린
 * 콜백(opl3_render 최대 13 ms)만큼 정지가 늦어지는 것은 결함이 아니라 계약이다.
 */

/* 워커 — 게스트 장치 상태를 만지는 구간.  중첩 가능. */
void guest_dev_enter(void);
void guest_dev_leave(void);

/* 정지자 — 돌아오면 정숙이 «확인» 된 상태다.  반드시 짝을 맞춰 풀 것. */
void guest_quiesce_begin(void);
void guest_quiesce_end(void);

/* 계측 (상시).  ★holdoffs 가 0 이 아니라는 것은 **구멍이 실재했다는 증거**다 —
 * 그 순간 워커가 저장 중인 장치 상태를 만지려 했다는 뜻이다.  wait_max 는 이
 * 프로토콜이 무는 비용(가장 느린 콜백이 끝나기를 기다린 시간). */
extern UINT64 g_quiesce_count;      /* 정지 횟수 */
extern UINT64 g_quiesce_holdoffs;   /* 정지 때문에 대기한 워커 진입 횟수 */
extern UINT64 g_quiesce_wait_max_us;/* ack 를 기다린 최대 시간 */

#endif /* GUEST_QUIESCE_H */
