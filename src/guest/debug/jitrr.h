#ifndef GUEST_DEBUG_JITRR_H
#define GUEST_DEBUG_JITRR_H

#include <efi.h>

/*
 * jitrr — 게스트 실행의 «비결정 입력» 기록/재생 (JIT_RECORD / JIT_REPLAY).
 *
 * JIT 축에서 게스트가 도는 코드는 결정적이다.  같은 시작 상태에서 갈리는 것은 밖에서
 * 들어오는 것뿐이고, 그 입구는 닫힌 집합이다:
 *
 *   A (정확한 gcount 에 떨어지는 사건)
 *     IRQ      — 경계에서 배달된 벡터 (JIT 배달 자리 네 곳, run.c jit_deliver_extint)
 *     DMA      — ISA DMA 가 게스트 RAM 에 쓴 바이트 (dma.c — 워커 스레드, 시각이 비결정)
 *   B (게스트가 «읽어서» 보는 값 — 순서대로 소비)
 *     IN       — 모든 포트 읽기 (ioport_dispatch — JIT·VM·문자열 원소 전부)
 *     MMIO     — 장치 영역 읽기 (mmio.c 의 region read 한 곳)
 *     TSC/MSR  — RDTSC · RDMSR 결과 (handlers.c)
 *     BLOB     — 동기 DMA(BMDMA) 가 디스크에서 옮긴 섹터의 체크섬 (디스크 상태가 다르면 DESYNC)
 *
 * 기록 판은 라이브로 돌며 위를 파일에 적는다.  재생 판은 장치를 그대로 돌리되
 *   · 라이브 IRQ 는 배달하지 않는다(PIC 에 쌓일 뿐) — 기록된 IRQ 만 그 gcount 에 강제 배달,
 *   · 라이브 ISA DMA 의 RAM 쓰기는 버리고 기록된 바이트를 그 gcount 에 쓴다,
 *   · B 값은 라이브 핸들러를 부른 뒤(부수효과 유지) 기록값으로 덮는다.
 * 재생이 끝나면(파일 소진 · JIT_BUDGET 핸드오프) 라이브 IRQ 로 돌아간다.
 *
 * 어긋남은 조용히 넘기지 않는다: B 의 종류·포트·주소, IRQ 의 CS:IP·B 위치가 기록과
 * 다르면 [jit-rr] DESYNC 를 찍고 VMM 을 끝낸다 (exit 3).
 */

enum { JRR_OFF = 0, JRR_RECORD = 1, JRR_REPLAY = 2 };
extern volatile UINT8 g_jrr_mode;

/* 게스트 명령 흐름에서 온 접근인가 — vCPU 스레드만 기록/재생한다 (렌더·UI 스레드의 읽기는 아니다). */
extern __thread BOOLEAN t_jrr_vcpu;
static inline BOOLEAN jrr_active_here(void) { return g_jrr_mode != JRR_OFF && t_jrr_vcpu; }

/* JIT 설정 시점(vCPU 스레드)에 env 를 읽는다.  켜졌으면 TRUE — 호출자가 정확 계수(§xcount)를 무장한다. */
BOOLEAN jrr_init_from_env(void);

/* ── B: 읽은 값.  기록 = *val 을 적는다 · 재생 = *val 을 기록값으로 바꾼다. */
void jrr_in  (UINT16 port, UINT8 size, UINT32 *val);
void jrr_mmio(UINT32 gpa,  UINT8 size, UINT32 *val);
enum { JRR_U64_TSC = 1, JRR_U64_MSR = 2 };
void jrr_u64 (UINT8 kind, UINT32 id, UINT64 *val);
enum { JRR_BLOB_BMDMA = 1 };
void jrr_blob(UINT8 kind, const UINT8 *p, UINT32 len);

/* ── A: 기록 쪽. */
void jrr_rec_irq(UINT64 gc, UINT8 vec, UINT32 lin, UINT32 st);   /* st = 배달 직전 게스트 상태 해시 (run.c jrr_state_hash) */
/* ISA DMA 의 RAM 쓰기 직전 (어느 스레드든).  TRUE = 호출자가 실제로 쓴다(끔·기록), FALSE = 재생(버린다). */
BOOLEAN jrr_dma_write(UINT32 phys, const UINT8 *p, UINT32 len);
/* 기록 판에서 JIT 이 못 한 배달(VM 리프 등) — 재생이 따라갈 수 없으니 경고로 남긴다. */
void jrr_note_unreplayable(const char *what);

/* ── A: 재생 쪽 (vCPU 스레드). */
/* 다음 사건의 gcount (0 = 없음).  예산 스케줄러가 기본 큐와 함께 본다. */
UINT64 jrr_next_gc(void);
/* now 이하의 DMA 사건을 적용하고, now 에 IRQ 가 있으면 그 벡터를 *vec 에 (TRUE).
 * lin = 현재 CS:IP 의 선형 주소 (기록과 대조). */
BOOLEAN jrr_take_due(UINT64 now, UINT32 lin, UINT32 st, UINT8 *vec);
/* HLT 안: now 에 배달할 IRQ 가 기록돼 있나 (DMA 는 건너뛰고 본다). */
BOOLEAN jrr_irq_due_at(UINT64 now);
/* 재생을 끝내고 라이브로 돌아간다 (파일 소진 · 핸드오프). */
void jrr_end_replay(const char *why);
/* 어긋남 — 찍고 끝낸다. */
void jrr_desync(const char *what, UINT64 a, UINT64 b);

#endif /* GUEST_DEBUG_JITRR_H */
