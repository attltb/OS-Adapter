#ifndef UI_CONSOLE_H
#define UI_CONSOLE_H

#include <efi.h>

/*
 * ui_console.h — Layer 3: 키-구동 디버그 콘솔.
 *
 * Ctrl+Alt+B 핫키(또는 중단점 HIT)로 RUNNING 에서 직접 진입하며 게스트를
 * 정지시킨다(다른 Layer 3 앱이 Setup 메뉴로 진입하는 것과 다름).  텍스트
 * 라인 REPL — 기존 qctl `chk-cmd` 문법을 앱-내 파서로 이식, COM2 바이트
 * 프로토콜을 대체.  출력은 화면 + serial 미러(헤드리스 Claude 직독).
 *
 * 모드 전이:
 *   RUNNING/PAUSED_NO_UI ──(Ctrl+Alt+B / bp HIT)──► CONSOLE  (게스트 정지)
 *   CONSOLE ──(`cont` / Esc)──► prev (게스트 재개)
 *
 * docs/debug/DESIGN-DEBUG-PIVOT.md 기둥 2.
 */

void    ui_console_enter(void);
void    ui_console_leave(void);

/* Put «how to open it» on the log screens' prompt row (the console is closed). */
void    ui_console_idle_prompt(void);

/* 키 입력(스캔코드).  라인 에디터에 누적, Enter 시 명령 실행. */
void    ui_console_handle_key(UINT16 key, BOOLEAN down);

/* Esc 처리.  TRUE = 콘솔이 소비(내부 상태 닫음), FALSE = 콘솔 종료해도 됨. */
BOOLEAN ui_console_handle_escape(void);

/* 콘솔이 종료를 요청했는지(예: `cont` 명령).  TRUE 면 ui.c 가 leave. */
BOOLEAN ui_console_consume_exit_request(void);

/* 매 tick 렌더(필요 시). */
void    ui_console_tick(void);

#endif /* UI_CONSOLE_H */
