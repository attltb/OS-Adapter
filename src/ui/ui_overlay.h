#ifndef UI_OVERLAY_H
#define UI_OVERLAY_H

#include <efi.h>

/*
 * ui_overlay.h — 오버레이 공통 메타데이터.
 *
 * "오버레이" = 입력 포커스를 잡고 본문 위에 떠 있는 UI 레이어.  현재
 * 적용 대상: ui_modal (Info / Confirm), ui_setup (popup / sub-form /
 * root + 모든 sub-state), Layer 1 floating 메뉴.  앞으로 추가될 file
 * picker, 게스트 알림 토스트 (interactive), wizard 단계 등도 같은
 * 메타데이터를 공유.
 *
 * 각 오버레이의 상태 구조체에 ui_overlay_traits_t 필드를 임베드하고,
 * 모듈 측 우클릭/dismiss 핸들러가 이 trait 을 참조해 동작 결정.  단일
 * 부울 추가 시 별도 헤더가 과해 보일 수 있지만, future trait (modal
 * shadow / persist on app switch / ...) 추가 시 자연스럽게 확장되도록
 * 컨테이너부터 만들어 둠.
 */

typedef struct {
    /* 오버레이 위에서 마우스 우클릭이 dismiss (Esc 등가) 트리거.
     * 디폴트 컨벤션 = TRUE (모든 일반 오버레이).  치명적 alarm 처럼
     * 실수 클릭이 위험한 경우만 FALSE 로 명시. */
    BOOLEAN right_click_dismisses;
} ui_overlay_traits_t;

#endif /* UI_OVERLAY_H */
