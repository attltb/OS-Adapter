#ifndef UI_TOAST_H
#define UI_TOAST_H

#include <efi.h>
#include "render/surface.h"

/*
 * ui_toast.h — 짧은 비모달 알림.
 *
 * 하단 좌측에 CGA_BLUE 배경 + CGA_WHITE 글씨로 한 줄 표시.  3 초 후
 * 자동 dismiss.  새 토스트가 오면 이전 것은 즉시 교체 (stack 없음).
 *
 * 수명 타이머는 raw TSC 기반 (host clock) — PAUSED_NO_UI 중에도 계속
 * 카운트다운되어 사용자가 UI 전환을 해도 자연스럽게 사라진다.
 *
 * 렌더 경로: present_frame 이 compositor → cursor → modal → toast 순서로
 * composite_surface 에 직접 덮어 그린다 (옵션 C 패턴).
 */

/* 메시지를 즉시 표시.  이전 토스트는 덮어쓴다.  msg 는 ASCII,
 * 최대 TOAST_MAX_LEN 까지 그 이후는 잘린다. */
void ui_toast_show(const char *msg);

/* present_tick 에서 호출.  TTL 경과했으면 invisible 로 전환. */
void ui_toast_tick(void);

/* composite_surface 에 현재 토스트를 덮어 그린다.  invisible 이면 그리지
 * 않고 {0,0,0,0} 리턴.  그렸으면 그린 픽셀 rect (shadow 포함) 리턴 —
 * orchestrator 가 prev/cur dirty 마킹에 사용. */
rect_t ui_toast_draw_onto(surface_t *out);

/* 현재 가시 여부.  모달이 토스트 위치와 겹칠지 판단할 때 등. */
BOOLEAN ui_toast_is_visible(void);

/* §post-overlay-token — see ui_modal_state_token(). */
UINT64 ui_toast_state_token(void);

/* ---- Volume bar (§host-vol · 2026-12-25 user) ----
 * «Volume ▮▮▮▮▯▯ 55 %» at the bottom centre while the volume changes, gone 1.5 s after the last change.  Drawn over
 * the finished picture like the toast: the guest neither stops nor sees it. */
void    ui_volbar_show(UINT32 percent, BOOLEAN muted);
rect_t  ui_volbar_draw_onto(surface_t *out);
UINT64  ui_volbar_state_token(void);

#endif /* UI_TOAST_H */
