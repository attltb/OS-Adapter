#ifndef UI_SNAPSHOT_H
#define UI_SNAPSHOT_H

#include <efi.h>

/*
 * ui_snapshot.h — Layer 2 동급: OS Adapter Snapshot Utility (풀스크린).
 *
 * 렌더 타겟은 hypervisor_surface 전체 (720×400, 80×25 cell).  compositor
 * 가 LAYER_HYPERVISOR_ONLY 경로로 이 surface 를 단독 표시하므로 게스트
 * 콘텐츠가 보이지 않는다.  UI 본체는 스크린샷 갤러리 뷰어와 같은 Turbo
 * Vision 패턴 — 메뉴바 + 풀스크린 박스 + 좌측 슬롯 리스트 + 우측 디테일
 * 패널 + 하단 핫키 스트립.  설계 문서: docs/host/DESIGN-SNAPSHOT-UX.md.
 *
 * 모드 전이:
 *   ACTIVE(Layer1 "Snapshot..." 선택) ──► SNAPSHOT
 *   SNAPSHOT (Esc)                    ──► ACTIVE (Layer 1 메뉴 복귀)
 *   SNAPSHOT (핫키)                   ──► prev_non_active_mode (Layer 1 건너뜀)
 *
 * TSC 는 SNAPSHOT 중에도 계속 pause 상태 — ACTIVE 진입 시 이미 동결됐고
 * Esc 로 ACTIVE 로 돌아가도 동일 (Setup 과 동일 패턴).
 *
 * 현재 본 파일은 골격만 — 풀스크린 placeholder 박스 + 타이틀 + Esc 종료.
 * List / Detail / 메뉴바 / 키 핸들링 / Save·Load·Delete·Rename 액션은
 * 후속 단계.
 */

void ui_snapshot_enter(void);
void ui_snapshot_leave(void);

void ui_snapshot_handle_key(UINT16 key, BOOLEAN down);

/* Esc 처리 분기.  sub-modal (예: 향후 Save Progress, Delete confirm) 이
 * 열려 있으면 한 단계 pop 하고 TRUE.  최상위 (리스트 화면) 면 FALSE →
 * 호출자 (ui.c) 가 ACTIVE 로 빠져나간다. */
BOOLEAN ui_snapshot_handle_escape(void);

void ui_snapshot_tick(void);

/* Save / Load / Discard 류 액션이 만든 종료 요청.
 *
 *   UI_SNAPSHOT_EXIT_NONE     — 종료 요청 없음 (계속 SNAPSHOT).
 *   UI_SNAPSHOT_EXIT_ACTIVE   — Layer 1 메뉴로 (Esc 는 ui.c 가 별도 처리).
 *   UI_SNAPSHOT_EXIT_RUNNING  — 게스트로 직행 (Layer 1 건너뜀).  Load
 *                               성공 시 사용 — 사용자가 의식적으로
 *                               commit 한 액션이라 메뉴 한 번 더 거치게
 *                               안 함.
 *
 * ui.c 가 매 tick 후 ui_snapshot_consume_exit_request() 호출 — 결과에
 * 따라 leave_snapshot_to_active() / leave_snapshot_direct() 분기. */
typedef enum {
    UI_SNAPSHOT_EXIT_NONE = 0,
    UI_SNAPSHOT_EXIT_ACTIVE,
    UI_SNAPSHOT_EXIT_RUNNING,
} ui_snapshot_exit_t;

ui_snapshot_exit_t ui_snapshot_consume_exit_request(void);

/* ===== Mouse 지원 (CURSOR_FOCUS_SNAPSHOT 좌표계) ===================== *
 * px/py 는 hypervisor 풀스크린 픽셀 좌표 (720×400).                     *
 * 현재 골격 단계에선 hover/click 모두 no-op — 본문 wire 후 채워짐.       */
void ui_snapshot_handle_hover(INT32 px, INT32 py);
BOOLEAN ui_snapshot_handle_click(INT32 px, INT32 py, UINT8 button);

/* ===== Quick Save / Quick Load — 변동 핫키 액션 =====================
 * UI 진입 없이 게스트 모드 위 오버레이로 즉시 동작.  Slot 1 (engine slot
 * 0) 을 자동 덮어쓰기 (Save) 또는 즉시 복원 (Load).  결과는 토스트로 표시.
 * design doc §Quick Save / Quick Load 참조 — Hotkey Bindings UI wire 까지
 * 는 디버그 빌드의 Ctrl+Alt+F5 / F6 가 임시 default. */
void ui_snapshot_quick_save(void);
void ui_snapshot_quick_load(void);

/* Quick Save/Load 의 progress modal 이 떠 있는 동안만 TRUE — ui_layer()
 * 가 RUNNING 위 LAYER_OVERLAY 를 강제할지 판단할 때 사용.  외부 캐싱 X. */
BOOLEAN ui_snapshot_quick_progress_active(void);

/* §snap-progress — the hotkeys post (input thread); ui_snapshot_quick_tick runs the op from
 * ui_tick (present thread) so Esc can reach it.  quick_busy = posted or running (keys go to the UI). */
void    ui_request_quick_save(void);
void    ui_request_quick_load(void);
void    ui_snapshot_quick_tick(void);
BOOLEAN ui_snapshot_quick_busy(void);

#endif /* UI_SNAPSHOT_H */
