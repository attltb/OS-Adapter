#ifndef UI_MEMVIEW_H
#define UI_MEMVIEW_H

#include <efi.h>

/*
 * ui_memview.h — Layer 3: Memory Viewer 풀스크린 inspection app.
 *
 * 좌측 hex, 우측 ASCII, 한 줄당 16 byte (docs/host/DESIGN-HYPERVISOR-UI.md
 * §App: Memory Viewer).  읽기 전용.  Tab 으로 hex/ASCII 컬럼 커서 포커스
 * 전환은 후속 (현재 골격엔 없음).
 *
 * 모드 전이:
 *   SETUP (Tools > Diagnostics > Memory Viewer)  ──► MEMVIEW
 *   MEMVIEW (Esc / Alt-X)                        ──► SETUP (한 단계 pop)
 *   MEMVIEW (핫키)                               ──► prev_non_active_mode (즉시)
 *
 * Setup state 보존 — HOSTLOG / EXEC 와 동일 패턴.
 *
 * 본 골격 — 진입 시 CS:IP 페이지로 시작, ↑↓/PgUp/PgDn 스크롤, F5 Refresh.
 * Goto / Find / Tab 컬럼 토글은 후속 (design doc §App: Memory Viewer 미정).
 */

void ui_memview_enter(void);
void ui_memview_leave(void);

void ui_memview_handle_key(UINT16 key, BOOLEAN down);
BOOLEAN ui_memview_handle_escape(void);

void ui_memview_tick(void);

typedef enum {
    UI_MEMVIEW_EXIT_NONE  = 0,
    UI_MEMVIEW_EXIT_SETUP,
} ui_memview_exit_t;

ui_memview_exit_t ui_memview_consume_exit_request(void);

void ui_memview_handle_hover(INT32 px, INT32 py);
BOOLEAN ui_memview_handle_click(INT32 px, INT32 py, UINT8 button);

#endif /* UI_MEMVIEW_H */
