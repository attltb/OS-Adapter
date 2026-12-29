#ifndef UI_EXEC_H
#define UI_EXEC_H

#include <efi.h>

/*
 * ui_exec.h — Layer 3: Execution State 풀스크린 inspection app.
 *
 * 좌측 disasm · 우상 레지스터 · 우하 스택의 삼분할 (docs/DESIGN-
 * HYPERVISOR-UI.md §App: Execution State).  실행 제어 없음 (passive
 * inspection — 같은 doc §디버거 posture: A 참조).
 *
 * 모드 전이:
 *   SETUP (Tools > Diagnostics > Execution State)  ──► EXEC
 *   EXEC (Esc / Alt-X)                             ──► SETUP (한 단계 pop)
 *   EXEC (핫키)                                    ──► prev_non_active_mode (즉시)
 *
 * Setup state 보존 — Layer 3 → Layer 2 복귀 시 ui_setup_mark_dirty()
 * 만 호출, ui_setup_enter 로 reset 안 함.  HOSTLOG 와 동일 패턴.
 *
 * 본 골격 단계 — 진입 시점 vCPU state snapshot + disasm/regs/stack 렌더
 * + Esc/Alt-X.  Goto / Find / 스크롤은 후속 (design doc §App: Execution
 * State 미정 항목).
 */

void ui_exec_enter(void);
void ui_exec_leave(void);

void ui_exec_handle_key(UINT16 key, BOOLEAN down);

/* Esc 처리 분기.  현재 골격엔 sub-modal 없음 → 항상 FALSE → 호출자가
 * SETUP 으로 빠져나감. */
BOOLEAN ui_exec_handle_escape(void);

void ui_exec_tick(void);

typedef enum {
    UI_EXEC_EXIT_NONE  = 0,
    UI_EXEC_EXIT_SETUP,
} ui_exec_exit_t;

ui_exec_exit_t ui_exec_consume_exit_request(void);

/* 마우스 — 골격 단계 no-op. */
void ui_exec_handle_hover(INT32 px, INT32 py);
BOOLEAN ui_exec_handle_click(INT32 px, INT32 py, UINT8 button);

#endif /* UI_EXEC_H */
