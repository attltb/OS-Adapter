#ifndef UI_H
#define UI_H

#include <efi.h>
#include "render/compositor.h"

/*
 * ui.h — Hypervisor UI state + entry points.
 *
 * Mode states:
 *   UI_MODE_BOOT          Pre-VM boot phase — vcpu_run 전.  Vintage POST
 *                         화면이 hypervisor_surface 에 그려짐.  핫키 비활성,
 *                         input_router 는 DEL 만 큐에 누적 (R3 detection).
 *                         vmm_main 의 setup 끝에 ui_leave_boot() 가 RUNNING
 *                         으로 전이.
 *   UI_MODE_RUNNING       guest 정상 실행, 오버레이 없음.
 *   UI_MODE_ACTIVE        Layer 1 오버레이 표시, TSC 기반 guest timer 축
 *                         정지.  input_router 가 키를 UI 이벤트 큐로 라우팅.
 *   UI_MODE_PAUSED_NO_UI  guest timer 축 정지 유지하되 오버레이 숨김.
 *                         "박스만 없는 똑같은 pause 상태".  이 상태에서
 *                         Ctrl+Alt+Pause / Ctrl+Alt+F12 로 UI 재진입 시
 *                         "Pause" 자리에 "Resume" 이 나타난다.
 *
 * 연결된 것:
 *   - 핫키 scancode swallow (Ctrl+Alt+Pause / Ctrl+Alt+F12 모두 guest 에
 *     절대 도달하지 않음).  input_router + ui_enter_pause 의 kbd break/
 *     make 주입이 guest 상태 봉합까지 수행.
 *   - TSC 기반 guest pause: mode 가 ACTIVE 또는 PAUSED_NO_UI 이면 tsc
 *     동결.  mode 가 RUNNING 이면 tsc live.  RUNNING ↔ ACTIVE 전이에서만
 *     tsc_pause_begin/end 호출, ACTIVE ↔ PAUSED_NO_UI 전이는 tsc 무관.
 *     BOOT 은 guest 가 시작도 안 했으므로 tsc pause 의미 없음.
 *   - Layer 1 메뉴 네비게이션 (↑/↓/Enter/Esc/Turbo-Vision 핫키 글자).
 *     ui_tick() 이 present_tick 에서 host clock 으로 드레인.
 *   - Compositor layer 선택: BOOT/SETUP → LAYER_HYPERVISOR_ONLY, ACTIVE →
 *     LAYER_OVERLAY, 그 외 → LAYER_GUEST_ONLY.
 *
 * 연결되지 않은 것 (의도적):
 *   - 마우스 absolute 좌표 적분 + 클릭 히트테스트 (step 5 예정).
 *   - Setup / Snapshot / Screen Capture 실제 동작 (placeholder log).
 *   - Layer 2 (풀스크린 BIOS Setup).
 */

typedef enum {
    /* Pre-VM 부팅 화면 단계 — vmm_main.c 의 ui_init 호출 시 초기 mode.
     * vmm_main 안에서 setup 이 끝나고 vcpu 직전에 ui_leave_boot() 로 RUNNING
     * 으로 전이.  핫키 / 메뉴 / 게스트 입력 모두 비활성. */
    UI_MODE_BOOT,
    UI_MODE_RUNNING,
    UI_MODE_ACTIVE,
    UI_MODE_PAUSED_NO_UI,
    /* Layer 2 — 풀스크린 BIOS Setup Utility.  ACTIVE 에서 "OS Adapter Setup"
     * 항목 선택 시 진입.  Esc 로 ACTIVE 복귀 (Layer 1 메뉴 재등장).
     * 핫키로 나가면 prev_non_active_mode 로 즉시 복귀 (Layer 1 건너뜀).
     * TSC 는 ACTIVE 와 동일하게 동결 유지. */
    UI_MODE_SETUP,
    /* Layer 2 동급 — 풀스크린 Snapshot Utility.  ACTIVE 에서 "Snapshot..."
     * 항목 선택 시 진입.  Setup 과 동일한 모드 전이/TSC 정책: Esc 로
     * ACTIVE 복귀, 핫키로는 prev_non_active_mode 로 즉시 복귀.  설계
     * 문서: docs/host/DESIGN-SNAPSHOT-UX.md. */
    UI_MODE_SNAPSHOT,
    /* Layer 3 — 풀스크린 inspection app.  SETUP 의 Tools > Diagnostics
     * 안의 항목 (Host Log 등) 활성화로 진입.  Esc 는 SETUP 으로 한 단계
     * pop (각 레이어 Esc=한 단계 pop 원칙).  핫키로는 prev_non_active_mode
     * 로 즉시 복귀 (Setup·Snapshot 과 동일).  TSC 동결 유지.  설계
     * 문서: docs/host/DESIGN-HYPERVISOR-UI.md §풀스크린 DOS 앱 Shell.
     *
     * 현재 구현: HOSTLOG / EXEC / MEMVIEW / SCREENSHOT / USBDISKS.  앱마다 mode
     * 분리 — 각자의 키 핸들러 / exit 정책을 가져 라우팅이 가장 단순. */
    UI_MODE_HOSTLOG,
    UI_MODE_EXEC,
    UI_MODE_MEMVIEW,
    UI_MODE_SCREENSHOT,
    UI_MODE_USBDISKS,
    /* The screen condition editor (Tools ▶ Input & Output Macro · DESIGN-MACRO §5.1 · ui_mscreen.c): the guest's
     * picture, dimmed, at its own size — from Setup (Esc back there) or by its hotkey (Esc back to the guest). */
    UI_MODE_MSCREEN,
    UI_MODE_MACROAPP,     /* Layer 3 — Input & Output Macro (ui_macroapp.c · DESIGN-MACRO §11) */
    /* Layer 3 동급 — 키-구동 디버그 콘솔.  다른 Layer 3 앱과 달리 Setup 메뉴가
     * 아니라 Ctrl+Alt+B 핫키(또는 중단점 HIT)로 RUNNING 에서 직접 진입하며
     * 게스트를 정지시킨다.  텍스트 라인 REPL(기존 qctl chk-cmd 문법) — COM2
     * 바이트 프로토콜 대체.  docs/debug/DESIGN-DEBUG-PIVOT.md 기둥 2. */
    UI_MODE_CONSOLE,
    /* OS Adapter Manager — 머신 없이 뜬 판 (OSA_MANAGER=1 · GRUB 의 Manager 항목).
     * 게스트가 없다: 핫키 · Layer 1 메뉴 · Setup 가족 전이 전부 없음.  화면은
     * 모니터 해상도 그대로 (ui_manager.c · render_ctx_grow_ui). */
    UI_MODE_MANAGER,
} ui_mode_t;

/* Ctrl+Alt+B / 중단점 HIT → RUNNING(또는 PAUSED_NO_UI)에서 디버그 콘솔로 직접
 * 진입(게스트 정지).  input_router·breakpoint 트리거가 호출. */
void ui_enter_console(void);

/* 호출 시점: framebuffer + hypervisor_surface 준비 후, guest 실행 전.
 * 초기 mode = BOOT.  vintage POST 화면이 hypervisor_surface 위에 살아있는
 * 동안 host_init / vmm_main setup 이 진행되는 상태. */
void ui_init(void);

/* vmm_main 의 setup_emu 끝 (vcpu_session 직전) 에서 호출.  BOOT → RUNNING
 * 으로 전이하면서 compositor layer 가 GUEST_ONLY 로 바뀌어 곧 SeaBIOS POST
 * 가 take over.  mode 가 BOOT 가 아니면 (R3 의 SETUP 진입 등 다른 경로로
 * 빠진 경우) no-op. */
void ui_leave_boot(void);
/* A notice shown once when the PC first runs (BOOT -> RUNNING): the guest stops under an info modal.  The strings must
 * outlive the call (static).  E.g. the Windows box runner with no hypervisor (host/win/whpx.c). */
void ui_post_boot_notice(const char *title, const char *const *lines, UINT32 nlines);

/* Pre-VM Setup 진입 — vmm_main 이 부팅 화면 끝에서 DEL 큐를 검사하고 호출.
 * BOOT → SETUP 전이.  TSC pause 는 게스트가 아직 시작 안 했으니 X.
 * Setup 종료 시 invoke_saveexit_action 이 mode 를 RUNNING 으로 직접
 * 설정 (UI_SETUP_EXIT_RUNNING 경로) → vmm_main 의 hlt loop 가 풀림. */
void ui_state_set_setup(void);

/* BOOT → MANAGER (vmm_main 의 Manager 판).  나가는 길은 ui_manager 가 쥔다
 * (머신 시작 = re-exec · 전원 끄기). */
void ui_state_set_manager(void);

/* 핫키(Ctrl+Alt+Pause / Ctrl+Alt+F12)에서 호출.  tri-state 전이:
 *   RUNNING       → ACTIVE      : tsc pause_begin + guest 상태 봉합 (break 주입).
 *   PAUSED_NO_UI  → ACTIVE      : tsc 그대로, guest 는 이미 정지. 메뉴만 표시.
 *   ACTIVE        → prev        : prev 가 RUNNING 이면 tsc pause_end + make 주입.
 *                                  prev 가 PAUSED_NO_UI 면 tsc 유지, 메뉴만 숨김.
 * ACTIVE 탈출 경로는 내부 item activation (Continue / Resume) 과 동일. */
void ui_toggle(void);

/* User-binding hotkey 디스패치 진입점 (input_router 가 setup_cfg.hotkeys
 * 매칭 chord 의 rising edge 에 호출).  내부적으로 현재 mode 검사 후
 * 적절한 모드 전이 / 즉시 액션 수행:
 *   - snapshot_open  : RUNNING/PAUSED_NO_UI → SNAPSHOT direct.  ACTIVE 면
 *                      Layer 1 메뉴 닫고 SNAPSHOT.  SETUP/Layer 3 면 no-op.
 *   - gallery_open   : 위와 같은 결로 SCREENSHOT (gallery).
 *   - capture        : mode 무관 즉시 PNG 캡처 (composite_surface 그대로).
 * Quick Save/Load 는 별도 API (ui_snapshot.h::ui_snapshot_quick_save/load). */
void ui_request_snapshot_open(void);
void ui_request_screenshot_gallery_open(void);
void ui_request_video_folder_open(void);
void ui_request_screenshot_capture(void);
/* §vidcap — Start / Stop Video Capture (L1 menu row · hotkey). */
void ui_request_video_capture_toggle(void);
/* Hotkeys (DESIGN-SETUP-LAYOUT.md §3.7): open Setup / an Inspection app / a drive's
 * media Picker straight from the guest (Esc returns to the guest), pause/resume. */
void ui_request_setup_open(void);
void ui_request_macroapp(void);              /* hotkey macro_app: the macro app, from the guest */
void ui_request_inspect(UINT8 which);        /* 0 Host Log · 1 Execution State · 2 Memory */
void ui_request_media_picker(UINT8 which);   /* 0..3 CD 1..4 (n-th CD-ROM in IDE order) · 4/5 floppy A/B */
/* Quick menus — small boxes over the paused guest, drawn like the Ctrl+Alt+Pause
 * menu, opened by their hotkeys (DESIGN-SETUP-LAYOUT.md §3.7).  Enter applies the
 * row and goes back to the guest; Esc goes back without a change. */
typedef enum { UI_QMENU_PERF = 1, UI_QMENU_DISPLAY, UI_QMENU_MEDIA } ui_qmenu_t;
void ui_request_quick_menu(ui_qmenu_t which);
void ui_request_pause_toggle(void);

/* Host clock (present_tick) 에서 호출.  UI 이벤트 큐를 드레인해 메뉴
 * 상태(selected index, item activation)를 업데이트하고 필요하면
 * hypervisor_surface 를 다시 그린다.  ACTIVE 가 아니면 큐만 비우고
 * 렌더는 skip. */
void ui_tick(void);

/* ACTIVE 전용 질의.  input_router 가 key_event 를 UI 큐로 enqueue 할지
 * 판단할 때 쓴다. */
BOOLEAN ui_is_active(void);

/* RUNNING 외 모든 모드.  "guest 가 활성 실행 중이 아님" 단일 질의.
 * input_router 의 kbd/mouse guest 드레인 guard + vcpu_run 의 VMRUN 게이트
 * 양쪽이 같은 답을 받아야 해서 통합.  BOOT/SETUP/ACTIVE/PAUSED_NO_UI 모두
 * TRUE — guest 활성 아닌 상태들 묶음. */
BOOLEAN ui_is_guest_paused(void);

/* ACTIVE 또는 SETUP — "UI 가 입력을 소비 중" 질의.  input_router 가
 * UI 이벤트 큐로 key 를 enqueue 할지 판단. */
BOOLEAN ui_consumes_input(void);

/* §ro-run — a question (ui_modal) over the POST screen, before the guest starts: while TRUE the UI reads the keyboard and
 * the mouse in BOOT mode too, for the modal alone. */
void    ui_boot_asking(BOOLEAN on);
BOOLEAN ui_boot_is_asking(void);

/* 현재 mode 를 그대로 반환.  라우터 외 diagnostic 용. */
ui_mode_t ui_mode(void);

/* TRUE 이면 현재 mode 가 Setup 또는 Setup 에서 진입한 Layer 3 sub-app
 * (Snapshot / Host Log / Execution State / Memory Viewer / Screenshot).
 * vc.c 의 pre-VM Setup busy-wait 루프가 "사용자가 정말 Setup 을 나갈
 * 때까지" 대기하도록 — 단순히 mode == UI_MODE_SETUP 만 검사하면 sub-
 * app 진입 시 루프가 조기 종료해 vcpu_session 이 사용자가 sub-app 안에
 * 있는 동안 시작돼버린다. */
BOOLEAN ui_mode_in_setup_family(void);

/* 현재 compositor layer.  ACTIVE → LAYER_OVERLAY, 그 외 → LAYER_GUEST_ONLY.
 * present_tick 이 매 프레임 조회. */
composite_layer_t ui_layer(void);

/* Post-compositor draws — orchestrator (present.c) 가 prev/cur rect 를
 * 추적하며 dirty 마킹한다.  각 함수는 자기가 그린 픽셀 rect 를 리턴,
 * 그리지 않은 frame 에선 {0,0,0,0}. */

/* compositor 가 composite_surface 를 조립한 뒤 present_frame 이 호출.
 * ACTIVE 일 때만 hot-spot (0,0) 의 Windows 3.x 화살표를 cursor 좌표에
 * 직접 덮어 그린다.  transparent pixel 은 skip → guest + 메뉴가 그대로
 * 보존. */
rect_t ui_draw_cursor_onto(surface_t *out);

/* [PAUSED] 우상단 인디케이터 post-compositor 드로.  PAUSED_NO_UI 그리고
 * ACTIVE-from-PAUSED_NO_UI 에서 표시, 그 외엔 no-op. */
rect_t ui_paused_indicator_draw_onto(surface_t *out);

/* §post-overlay-token — see ui_modal_state_token() (ui_modal.h). */
UINT64 ui_cursor_state_token(void);

/* §passthrough — [PAUSED] 표시기가 이번 프레임에 그리는가.  다른 요소는 state
 * token 0 이 같은 답을 주지만 이 표시기의 토큰은 모드 자체라 0 이 안 된다. */
BOOLEAN ui_paused_indicator_visible(void);
UINT64 ui_paused_state_token(void);

/* §vidcap — «REC m:ss» top-left while recording (post-compositor · token 0 = not drawn). */
rect_t ui_rec_indicator_draw_onto(surface_t *out);
UINT64 ui_rec_state_token(void);
void   ui_request_record_end(void);       /* §11.14 — the menu hotkey while recording input (input_router) */

#endif /* UI_H */
