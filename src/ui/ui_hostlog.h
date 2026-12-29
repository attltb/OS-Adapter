#ifndef UI_HOSTLOG_H
#define UI_HOSTLOG_H

#include <efi.h>

/*
 * ui_hostlog.h — Layer 3: Host Log 풀스크린 inspection app.
 *
 * 렌더 타겟은 hypervisor_surface 전체 (720×400, 80×25 cell).  공용 Layer 3
 * 쉘 (메뉴바 row 0 / 더블라인 박스 rows 1..23 / 핫키 스트립 row 24) 위에
 * 호스트 로그 sink (`serial_log_get` 의 ring) 의 스크롤 뷰를 그린다.
 * 설계 문서: docs/host/DESIGN-HYPERVISOR-UI.md §풀스크린 DOS 앱 Shell §App: Host Log.
 *
 * 모드 전이:
 *   SETUP (Tools > Diagnostics > Host Log)  ──► HOSTLOG
 *   HOSTLOG (Esc / Alt-X)                   ──► SETUP (한 단계 pop)
 *   HOSTLOG (핫키)                          ──► prev_non_active_mode (즉시)
 *
 * Layer 3 는 Layer 2 (Setup) 안에서 한 단계 더 들어가는 구조라 Esc 로 SETUP
 * 으로 복귀할 때 Setup state (current_form / selected_item) 는 보존된다 —
 * ui.c 가 ui_setup_mark_dirty() 만 호출, ui_setup_enter 로 reset 안 함.
 *
 * 본 골격 단계 — 스크롤 + 소스 prefix + Refresh 만.  Find (F3) / Clear /
 * Export / View Source filter / 메뉴 dropdown 은 후속 (design doc §App:
 * Host Log "미정" 항목들).
 */

/* SETUP → HOSTLOG 전이 시 ui.c 가 호출.  로그 ring 을 한 번 스캔해 line
 * index 를 빌드하고 스크롤은 바닥 (가장 최근 줄) 으로 정렬한다. */
void ui_hostlog_enter(void);

/* HOSTLOG → SETUP / 다른 모드 전이 시 ui.c 가 호출. */
void ui_hostlog_leave(void);

void ui_hostlog_handle_key(UINT16 key, BOOLEAN down);

/* Esc 처리 분기.  현재 골격 단계엔 sub-modal 없음 → 항상 FALSE 반환 →
 * 호출자 (ui.c) 가 SETUP 으로 빠져나간다.  Find/Clear 등 sub-modal 도입 시
 * 열려있으면 한 단계 pop 하고 TRUE 로 갈 자리. */
BOOLEAN ui_hostlog_handle_escape(void);

void ui_hostlog_tick(void);

/* 액션이 만든 종료 요청.  현재는 Alt-X 만 사용 — Esc 와 의미 동일하지만
 * Esc 는 ui.c 의 escape 라우팅을 거치므로 별도.
 *
 *   UI_HOSTLOG_EXIT_NONE  — 종료 요청 없음.
 *   UI_HOSTLOG_EXIT_SETUP — SETUP 으로 한 단계 pop. */
typedef enum {
    UI_HOSTLOG_EXIT_NONE  = 0,
    UI_HOSTLOG_EXIT_SETUP,
} ui_hostlog_exit_t;

ui_hostlog_exit_t ui_hostlog_consume_exit_request(void);

/* ===== Mouse — 골격 단계 no-op, 후속에서 wheel scroll / 메뉴 클릭 wire. */
void ui_hostlog_handle_hover(INT32 px, INT32 py);
BOOLEAN ui_hostlog_handle_click(INT32 px, INT32 py, UINT8 button);

#endif /* UI_HOSTLOG_H */
