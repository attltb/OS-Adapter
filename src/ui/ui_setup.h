#ifndef UI_SETUP_H
#define UI_SETUP_H

#include <efi.h>

/*
 * ui_setup.h — Layer 2: OS Adapter Setup Utility (풀스크린 AMI 스타일).
 *
 * 렌더 타겟은 hypervisor_surface 전체 (720×400, 80×25 cell).  compositor
 * 가 LAYER_HYPERVISOR_ONLY 경로로 이 surface 를 단독 표시하므로 게스트
 * 콘텐츠가 보이지 않는다 (Setup 은 풀-리플레이스먼트).  게스트 자체의
 * 비디오 모드 레지스터는 변경하지 않음 — 게스트는 이미 pause 상태.
 *
 * 모드 전이:
 *   ACTIVE(Layer1 "OS Adapter Setup" 선택) ──► SETUP
 *   SETUP (Esc)                           ──► ACTIVE (Layer 1 메뉴 복귀)
 *   SETUP (핫키)                          ──► prev_non_active_mode (Layer 1 건너뜀)
 *
 * TSC 는 SETUP 중에도 계속 pause 상태 — ACTIVE 진입 시 이미 동결됐고
 * Esc 로 ACTIVE 로 돌아가도 동일.
 *
 * 현재 본 파일은 골격만:
 *   - 상단 탭 바 (Main / Advanced / Boot / Tools / Save & Exit)
 *   - 하단 F-key 힌트 줄
 *   - 본문 영역은 "Under construction" placeholder
 *   - 좌우 방향키 로 탭 이동.  세부 항목 편집은 후속.
 *
 * 저장소 배선 (후속):
 *   - 디스크 구성 관련 항목 → /TOPOLOGY.INI (topology_save)
 *   - 부트 관련 항목 → /BOOT.INI (boot_cfg)
 *   - 잔여 설정 → /SETUP.INI (meta_write_file 로 새로 만듦)
 */

/* Layer 1 의 "OS Adapter Setup" 선택 시 ui.c 가 호출.  Setup 상태를
 * Main 탭으로 리셋하고 hypervisor_surface 에 초기 그림. */
void ui_setup_enter(void);

/* Pre-VM 컨텍스트 마커.  vmm_main 이 부팅 화면에서 DEL 입력을 감지하고
 * Setup 으로 들어갈 때 ui_setup_enter 직전에 (TRUE) 호출, Setup 종료
 * 후 (FALSE) 호출.  영향:
 *   - "Save Changes and Exit" 메뉴 항목 숨김 (DV_PRE_VM_HIDE) — pre-VM
 *     에선 "어디로 exit?" 가 모호.  대신 "Save Changes and Reset" 이
 *     양쪽 공통 항목으로 사용된다.
 *   - "Save Changes and Reset" 은 양쪽 경로 모두 host_reset_cold() 로
 *     통일 — UEFI ResetSystem(EfiResetCold) 으로 펌웨어가 우리 EFI 앱을
 *     재기동, 부팅 화면 + 풀 POST 시퀀스가 사용자에게 다시 보인다.
 *   - leave_setup_direct 가 tsc_pause_end / held-key make 주입을 skip —
 *     pre-VM 진입은 tsc_pause_begin 을 부르지 않았고, guest 도 시작 전이라
 *     교환할 키 큐가 없다. */
void ui_setup_set_pre_vm(BOOLEAN flag);

/* leave_setup_direct 가 pause 정리(tsc_pause_end / kbd make 주입) 를 건너
 * 뛰어야 하는지 질의.  TRUE 면 entry 가 pre-VM 부팅 화면 DEL 경로였고
 * tsc 도 guest 입력 큐도 건드리지 않은 상태. */
BOOLEAN ui_setup_is_pre_vm(void);

/* Esc 혹은 핫키로 나갈 때 ui.c 가 호출.  hypervisor_surface 의 used
 * 리셋 — Layer 1 복귀 시엔 draw_layer1_menu 가, 게스트 복귀 시엔
 * clear_overlay_used 경로가 이어받는다. */
void ui_setup_leave(void);

/* ui_tick 이 SETUP 모드일 때 이벤트 큐에서 꺼내 전달.  Esc 는 ui.c 가
 * ui_setup_handle_escape() 로 먼저 분기시키므로 여기선 받지 않음 (탭
 * 네비게이션 · 항목 편집 · 드릴다운 전담). */
void ui_setup_handle_key(UINT16 key, BOOLEAN down);

/* Esc 처리 분기.  드릴다운 sub-form 이 열려 있으면 한 단계 pop 하고 TRUE
 * (Setup 모드 유지).  최상위 (탭 화면) 면 FALSE → 호출자 (ui.c) 가
 * ACTIVE 로 빠져나간다. */
BOOLEAN ui_setup_handle_escape(void);

/* ui_tick 말미에 호출 — dirty 하면 hypervisor_surface 재묘사. */
void ui_setup_tick(void);

/* Save & Exit / Discard & Exit / Save & Reboot 액션이 만든 종료 요청.
 *
 *   UI_SETUP_EXIT_NONE     — 종료 요청 없음 (계속 SETUP).
 *   UI_SETUP_EXIT_ACTIVE   — Layer 1 메뉴로 (현재 미사용; Esc 는 ui.c 가
 *                            ui_setup_handle_escape 로 별도 처리).
 *   UI_SETUP_EXIT_RUNNING  — 게스트로 직행 (Layer 1 건너뜀).  사용자가
 *                            의식적으로 commit/discard 한 액션이라
 *                            메뉴 한 번 더 거치게 안 함.
 *
 * ui.c 가 매 tick 후 ui_setup_consume_exit_request() 호출 — 결과에 따라
 * leave_setup_to_active() / leave_setup_direct() 분기. */
typedef enum {
    UI_SETUP_EXIT_NONE = 0,
    UI_SETUP_EXIT_ACTIVE,
    UI_SETUP_EXIT_RUNNING,
    /* Layer 3 launch — Tools > Diagnostics 안의 inspection 앱 항목 +
     * Tools > Snapshots > Manage Snapshots · Tools > Screenshots > Open Screenshot Gallery ·
     * Tools > Video Capture > Open Video Folder....
     * ui.c 는 SETUP → 해당 Layer 3 모드로 전이.  Layer 3 의 Esc 가
     * SETUP 으로 한 단계 pop (Setup 상태 보존).  현재 구현된 항목:
     *   UI_SETUP_EXIT_HOSTLOG    — Host Log 뷰어
     *   UI_SETUP_EXIT_EXEC       — Execution State 뷰어
     *   UI_SETUP_EXIT_MEMVIEW    — Memory Viewer
     *   UI_SETUP_EXIT_SCREENSHOT — Screenshot Gallery
     *   UI_SETUP_EXIT_USBDISKS   — USB Device Defaults (Main > Host USB)
     *   UI_SETUP_EXIT_SNAPSHOT   — Snapshot Utility */
    UI_SETUP_EXIT_HOSTLOG,
    UI_SETUP_EXIT_EXEC,
    UI_SETUP_EXIT_MEMVIEW,
    UI_SETUP_EXIT_SCREENSHOT,
    UI_SETUP_EXIT_USBDISKS,
    UI_SETUP_EXIT_SNAPSHOT,
    UI_SETUP_EXIT_MACROAPP,  /* Input & Output Macro — the macro app (Layer 3) */   /* the screen condition editor (Tools ▶ Input & Output Macro) */
} ui_setup_exit_t;

ui_setup_exit_t ui_setup_consume_exit_request(void);

/* Layer 3 등 외부 모드에서 SETUP 으로 복귀 시 호출.  Setup 의 내부 dirty
 * 플래그를 set 해 다음 ui_setup_tick 이 hypervisor_surface 에 자기 상태를
 * 다시 그리도록 한다 (current_form / selected_item 등 기존 Setup state 는
 * 보존됨).  Setup 진입 자체 (ui_setup_enter) 와 다름 — 이건 reset 없이
 * 화면만 redraw. */
void ui_setup_mark_dirty(void);

/* 동기 render — Layer 3 앱에서 Setup 으로 복귀할 때 mark_dirty 만 켜면 다음
 * tick 까지 한 프레임 검정으로 깜빡인다 (Layer 3 enter 의 동기 render
 * 패턴과 대칭이 안 맞음).  hypervisor_surface 를 같은 frame 에 채워
 * 직후 present_frame 이 정상 콘텐츠를 보여주도록 한다. */
void ui_setup_render_now(void);
/* Back from the screen condition editor: the Input & Output Macro page lists the conditions again. */
void ui_setup_macro_refresh(void);

/* ===== Mouse 지원 (CURSOR_FOCUS_SETUP 좌표계) =====================
 * px/py 는 hypervisor 풀스크린 픽셀 좌표 (= composite, 720×400).      *
 * 우선순위: 팝업 → 본문 → 탭바 → 우측패널 (no-op).  모달이 떠 있는    *
 * 동안엔 ui.c 가 이 함수들을 호출하지 않고 ui_modal_handle_* 로 라우팅. */

/* 마우스 hover — 커서가 움직였을 때만 호출됨.  hit-test 결과로
 * selected_item / popup_selected 를 갱신.  탭바 hover 는 시각 변경
 * 없으니 무시.  Aptio 식 — hover 와 키보드 ↑↓ 가 같은 selection 을 공유. */
void ui_setup_handle_hover(INT32 px, INT32 py);

/* 마우스 클릭 down.  button: 0=left (본문/팝업/탭바 hit-test 후 활성화 —
 * Enter 등가), 1=right (traits.right_click_dismisses 가 TRUE 면
 * handle_escape 호출 — Esc 등가).
 *
 * 반환: TRUE = setup 내부에서 클릭이 처리됨.  FALSE = 우클릭이 root
 * 까지 도달했고 더 이상 pop 할 sub-state 없음 — 호출자 (ui.c) 가
 * leave_setup_to_active 로 SETUP 자체를 종료해야 함. */
BOOLEAN ui_setup_handle_click(INT32 px, INT32 py, UINT8 button);

/* Hotkeys (DESIGN-SETUP-LAYOUT.md §3.7) — called while the guest runs.
 *   ui_setup_hotkey_apply      a value change (display · CPU Speed · eject),
 *                              recorded like a Setup edit; returns the toast
 *                              text, or NULL if `act` is not one of these.
 *   ui_setup_media_check       is there such a drive (which: 0..3 = CD 1..4, the
 *                              n-th CD-ROM drive in IDE order · 4/5 floppy A/B)?  *why = toast.
 *   ui_setup_open_media_oneshot  after Setup is entered: open that drive's Picker;
 *                              Setup leaves to the guest when the Picker closes. */
const char *ui_setup_hotkey_apply(UINT32 act);
/* TRUE while Tools ▶ Hotkey Bindings is capturing a chord — the router then lets
 * every chord through to the capture (the menu's own included). */
BOOLEAN     ui_setup_hotkey_capturing(void);
BOOLEAN     ui_setup_media_check(UINT8 which, const char **why);
void        ui_setup_open_media_oneshot(UINT8 which);
/* §picker-overlay — set before Setup is entered for that Picker, cleared once it is left: no Setup page is drawn, the
 * Picker's box goes over the (paused) guest. */
void        ui_setup_media_overlay(BOOLEAN on);
BOOLEAN     ui_setup_is_media_overlay(void);

/* Quick menus (ui.c) — the values they show and set.  Values: QV_FF 1/2/4/8 ·
 * QV_CPU_SPEED setup_cfg 의 cpu_speed 1 … CPU_SPEED_LAST (0 = 이 판에선 n/a) · QV_STRETCH stretch_mode_t · QV_AA/QV_CRT 0/1 ·
 * QV_SCANLINE/QV_RGB_MASK 0..3.  _set returns the toast text. */
typedef enum { QV_FF, QV_CPU_SPEED, QV_STRETCH, QV_AA, QV_CRT, QV_SCANLINE, QV_RGB_MASK,
               QV_ENGINE /* 1 JIT · 2 HV · 3 Hybrid */ } quick_var_t;
int         ui_setup_quick_get(quick_var_t v);
const char *ui_setup_quick_set(quick_var_t v, int val);
const char *ui_setup_quick_strength_name(int v);
/* §cpu-slow — CPU Speed values fastest first (Max · Real-time · 1/2 … 1/64) and their names («1/4 (75 MHz)»). */
#define     CPU_SPEED_LADDER_N 8
extern const UINT8 cpu_speed_ladder[CPU_SPEED_LADDER_N];
void        ui_setup_cpu_speed_name(UINT8 v, char *out, UINT32 cap);

typedef struct { UINT8 which; char name[12]; char image[260]; const char *empty; /* shown with nothing in: (empty) · a CD drive's (auto) · (none) */ char by_itself[40]; /* no image: the real drive's disc, a USB stick with a CD on it */ } ui_media_row_t;
UINT32      ui_setup_media_list(ui_media_row_t *out, UINT32 max);
const char *ui_setup_media_eject(UINT8 which);
void        elide_middle_to_cells(char *dst, UINT32 cap, const char *src, UINT32 max_cells);    /* «Alcorlink CO~HD720P Camer» */

#endif /* UI_SETUP_H */
