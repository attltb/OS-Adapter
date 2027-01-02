#ifndef UI_PICKER_H
#define UI_PICKER_H

#include <efi.h>
#include "render/surface.h"
#include "fs/volume.h"

/*
 * ui_picker.h — Setup 안에서 띄우는 파일 선택 모달.
 *
 * 동작 모델:
 *   - UI_MODE_SETUP 안의 sub-state.  별도 UI_MODE 가 아니다.
 *   - 모달 활성 시 ui_setup_* 핸들러는 모든 입력을 picker 로 라우팅.
 *   - draw_all() 가 popup 위에 picker 를 마지막으로 덮어 그림.
 *   - 종료 시 picker 가 result 에 (volume_idx, path) 또는 cancel 을 적재.
 *     Setup tick 이 consume 하여 어느 dyn 항목이 호출했는지에 따라
 *     pending_topology 또는 다른 working copy 에 반영.
 *
 * 디자인 출처: docs/host/DESIGN-HYPERVISOR-UI.md §파일 선택기 + Stage 4 합의
 * (project_fs_volume_stages 메모리).  Phase A 는 minimum viable.
 */

typedef enum {
    PICKER_FILTER_ISO_CD = 0,    /* *.iso;*.cue;*.mds;*.ccd;*.img — CD-ROM 컨텍스트 */
    PICKER_FILTER_FLOPPY,        /* *.ima;*.img;*.vfd;*.flp — Floppy 컨텍스트 */
    PICKER_FILTER_DISK,          /* *.img — 하드 디스크 이미지 (raw, DESIGN-GUEST-DISK.md) */
    PICKER_FILTER_ALL,           /* * */
    PICKER_FILTER_ROM,           /* *.rom;*.bin;*.raw;*.vbi;*.awd;*.ami;*.bio;*.001 … — a device ROM file (Devices ▶ … ▶ ROM File) */
    PICKER_FILTER_IMAGE,         /* *.bmp — a POST screen image (Boot ▶ POST Screen ▶ Settings) */
    PICKER_FILTER_EDID,          /* *.bin;*.edid;*.dat;*.raw — a monitor's EDID (Devices ▶ Display ▶ Monitor Model) */
    PICKER_FILTER_COUNT,
} ui_picker_filter_t;

/* Picker 띄우기.
 *   title       — 모달 상단에 표시 (e.g. "Select Floppy Image — Floppy A").
 *                 64 자 미만 권장.
 *   filter      — 기본 필터.  사용자가 토글 가능.
 *   trigger     — 호출자가 식별용으로 박는 임의 ID.  Setup 의 dyn 값을
 *                 그대로 넘김 — close 시 result.trigger 로 echo back.
 *   initial_ref — NULL/빈 문자열 = 첫 visible volume 의 root 에서 시작.
 *                 그 외엔 fs_volume_format_ref 형식의 ref 텍스트로,
 *                 picker 가 ref 풀어서 해당 볼륨/디렉토리/파일을 초기
 *                 선택으로 set.  매칭 실패 (볼륨 없음 / 파일 없음 / hidden
 *                 볼륨) 시 fallback 으로 root 시작.  매번 호출 시 buffer
 *                 사본을 사용하므로 caller 측 lifetime 부담 없음.
 *
 * 호출 직후 ui_picker_is_active() == TRUE.  fs_volume_init 이 이미
 * 끝나 있어야 한다 (host_init 단계에서 보장됨). */
void    ui_picker_open(const char *title,
                       ui_picker_filter_t filter,
                       UINT16 trigger,
                       const char *initial_ref);

/* §save-picker — the Picker as «where to make a new file»: OK (or Enter on any row of
 * the file list) returns the folder shown, as result.path ending in '/'.  The caller
 * asks for the file name.  Same keys and volumes otherwise. */
void    ui_picker_set_has_media(BOOLEAN on);   /* right after ui_picker_open: show the third button or not (§rom-ask) */
void    ui_picker_has_media(void);      /* right after ui_picker_open: the drive has something in, whatever folder it opened at — [Eject] */
void    ui_picker_open_save(const char *title, ui_picker_filter_t filter, UINT16 trigger,
                            const char *initial_ref);

BOOLEAN ui_picker_is_active(void);

/* 강제 종료 — 결과는 cancelled 로 표시.  외부에서 모드 전환 시 사용. */
void    ui_picker_dismiss(void);

/* 정상 종료 — 호출자가 OK 결과를 검증해서 수용한 후 picker 를 닫는
 * 경로.  cancel 표시 안 함 (이미 result 가 consume 된 상태 가정).
 * 거부 케이스에서는 호출하지 않으면 picker 가 그대로 살아 사용자가
 * 다른 파일을 다시 고를 수 있다. */
void    ui_picker_close(void);

/* §del-disk — Del on a file in the list hands its volume ref to `cb` (the caller decides
 * whether it may go and asks; the Picker only reports the key).  Set right after
 * ui_picker_open; every open clears it.  ui_picker_refresh() re-reads the directory
 * (after the caller deleted something), keeping the selection near where it was. */
void    ui_picker_set_delete_cb(void (*cb)(const char *ref, const char *name, UINT64 size_bytes));
/* §copy-disk — the same for F5 (the caller asks for a name and copies).
 * F1 lists the keys a Picker has. */
void    ui_picker_set_copy_cb(void (*cb)(const char *ref, const char *name, UINT64 size_bytes));
/* … and F6 (the caller asks for the new name and follows the references). */
void    ui_picker_set_rename_cb(void (*cb)(const char *ref, const char *name, UINT64 size_bytes));
void    ui_picker_refresh(void);

/* Setup 핸들러가 picker_active 일 때 라우팅. */
void    ui_picker_handle_key(UINT16 key, BOOLEAN down);

/* Esc 처리.  TRUE = 한 단계 pop (sub-state 였거나 picker 자체 close).
 * Setup 의 handle_escape 가 picker 우선순위로 먼저 호출. */
BOOLEAN ui_picker_handle_escape(void);

void    ui_picker_handle_hover(INT32 px, INT32 py);

/* 마우스 클릭.  반환값은 ui_setup_handle_click 와 같은 의미 (TRUE =
 * picker 가 처리, FALSE = picker 우클릭 dismiss 후에도 더 pop 할 게
 * 없는 상태 — 현재 picker 는 항상 TRUE 반환, root pop 은 picker
 * dismiss 가 알아서 함). */
BOOLEAN ui_picker_handle_click(INT32 px, INT32 py, UINT8 button);

/* draw_all() 말미에서 호출.  active 가 아니면 no-op. */
/* over_guest (§picker-overlay) = the box alone on hypervisor_surface, for the compositor to lay over the guest
 * (LAYER_OVERLAY — as the menu box); else over whatever the surface already shows (Setup). */
void    ui_picker_draw_onto(surface_t *s, BOOLEAN over_guest);
void    ui_picker_rect_px(rect_t *r);          /* the box + its shadow, in the 720x400 grid */

/* ================================================================== */
/* Result 폴링                                                         */
/* ================================================================== */

typedef struct {
    BOOLEAN  cancelled;
    BOOLEAN  ejected;          /* TRUE = 사용자가 [Eject] 눌러 슬롯 비우기.
                                * 이 경우 volume_idx / path 무의미.  cancelled
                                * 와 mutually exclusive (둘 다 FALSE 면 select). */
    UINT16    trigger;          /* open 시 넘긴 값 그대로 */
    UINTN    volume_idx;       /* fs_volume_get_info 인덱스 */
    char     path[FS_NAME_MAX];/* "/" 로 시작하는 절대 경로 (volume root 기준) */
} ui_picker_result_t;

/* picker 가 닫혔는지 polling.  TRUE 반환 시 *out 에 결과 채움 + 내부
 * 상태 클리어 (다음 호출은 FALSE).  닫힌 직후 한 tick 안에 반드시
 * consume 해야 함. */
BOOLEAN ui_picker_consume_result(ui_picker_result_t *out);

#endif /* UI_PICKER_H */
