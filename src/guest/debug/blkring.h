#ifndef GUEST_DEBUG_BLKRING_H
#define GUEST_DEBUG_BLKRING_H

#include <efi.h>
#include "tools/debug/config.h"

/*
 * blkring — JIT block-start trace ring.
 *
 * Records the start of every block the JIT executor begins — the block leg (a
 * native multi-insn chain) and the single-step leg (a 1-insn "block" under TF /
 * STI-MOV-SS shadow) alike — ONE 8-byte record per block into a lock-free ring.
 * The recorded value is the GUEST LINEAR address (CS.base + IP, mode-width
 * masked) — the actual location of the instruction, directly comparable to
 * snap_inspect `mem` dumps — plus the CS
 * selector for at-a-glance segment/mode context.  Captured AFTER any
 * window-entry IRQ vector or #PF redirect, so it is the address that runs.
 *
 * Built to read back the exact path of blocks leading into a freeze / V86
 * derail: a point-in-time register dump shows where the guest ended up, not how
 * it got there.  The whole ring dumps to /BLKRING.BIN (META) — readable while
 * the host is wedged, like the irqev ring.
 *
 * ★2026-09-21 (사용자 설계): 기록은 **블록 머리의 스텁 호출**이다 — 체인 인라이닝 뒤 C 디스패치는
 * 체인 안의 블록을 못 보므로(한 줄 = C 진입), 번역기가 `JIT_BLKRING=1` 일 때 블록마다
 * `mov esi, lin ; call [스텁]` 을 굽고 스텁이 플래그·집을 안 건드리며(mov/lea/movzx/jrcxz 만)
 * 한 줄을 적는다.  노브가 없으면 0 바이트 · 링 없음.  빌드 상수(DEBUG_BLKRING)는 갔다 —
 * 계측에 자주 쓰는 도구는 재빌드 없이 켜져야 한다.  링·포인터·남은 칸·수명 계수는 스텁이
 * abs32 로 짚는 전역이다 (jit.c §blkring-stub).
 */
extern BOOLEAN g_blkring_on;      /* 소비자가 있으면 켜진다 — blkring_init_env() §blkring-consumers */
void    blkring_init_env(void);   /* 노브 읽기 + 링 포인터 초기화 (jit_ensure 앞) */
/* 스텁이 짚는 상태 — 정의는 blkring.c.  레코드는 20 B (lin·cs·sp·eax·ecx·edx). */
extern UINT8  *g_blk_ptr;         /* 다음 레코드 자리 */
extern UINT64  g_blk_left;        /* 되감기까지 남은 칸 (0 이면 base 로) */
extern volatile UINT64 g_blk_n;   /* 수명 계수 */
UINT8  *blkring_base(void);
UINT64  blkring_slots(void);

/* Dump the entire ring to /BLKRING.BIN (META), or a caller-chosen path.  Coherent
 * when called on the JIT/BSP thread (the lone writer) — no freeze needed: there
 * is a single writer, so the dump just runs on (or is delegated to) that thread,
 * and a hard wedge stops that same writer anyway. */
void blkring_dump_file(void);
void blkring_dump_file_path(const char *path);
UINT64 blkring_count(void);

/* §anomaly-dump — 이상현상이 «난 순간» 의 실행 경로를 남긴다.
 *
 * IO 트레이스는 «어디서 멈췄나» 만 준다.  거기까지 어떻게 갔는지는 블록 링에만
 * 있고, 링은 롤링이라 사후에 뜨면 이미 덮여 있다.  그래서 조건이 성립하는 순간
 * 그 자리에서 뜬다.  태그마다 one-shot — 같은 이상현상이 반복돼도 첫 번째(원인에
 * 가장 가까운) 것을 덮지 않는다.  파일은 /BLK<TAG>.BIN 이라 어느 이상현상인지
 * 파일명만 봐도 갈린다. */
void blkring_anomaly(const char *tag);

/* 게스트 정지 감시 — 호스트 타이머 콜백(timer_register_host).
 *
 * ★vcpu.c 의 no-forward-progress 가드로는 이 모양을 못 잡는다.  그 가드는 실행
 * 루프 «안에서» BSP 가 스스로 판정하므로, vCPU 가 장치 뮤텍스에 블록돼 루프 상단에
 * 도달조차 못 하는 경우에는 영영 돌지 않는다 (debug_freeze_request 도 같은 이유로
 * 무력하다 — 서비스할 스레드가 바로 그 스레드다).
 *
 * 그래서 스레드 «밖에서» 재고, 재는 쪽이 직접 뜬다.  경합은 없다: 링의 유일한
 * writer 가 vCPU 인데 그게 멈춰 있는 상황이 바로 이 콜백이 발화하는 조건이다. */
/* ★서명은 `timer_func_t`(= `void (*)(void *, UINT64)`) 다 — 타이머에 등록되는
 *   콜백이므로 인수 하나짜리로 두면 **호환 안 되는 함수 포인터**로 넘어간다
 *   (SysV 에서 «우연히» 도는 것이지 정의된 동작이 아니다). */
void blkring_wedge_tick(void *arg, UINT64 sched);

/* §prot-watch 채집 — 렌더 스레드가 세운 보호이상 표지를 vCPU 스레드에서 거둔다
 * (TRAP_PROT).  JIT 디스패치 루프가 블록마다 부른다. */
void blkring_prot_poll(void);

/* §prot-watch — 화면에서 「Windows 보호 오류」 서명을 찾는다(렌더 스레드에서 호출). */
void blkring_screen_check(const UINT8 *vram, UINT32 len);



#endif /* GUEST_DEBUG_BLKRING_H */
