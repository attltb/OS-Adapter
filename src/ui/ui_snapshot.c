/*
 * ui_snapshot.c — Snapshot Utility 풀스크린 (Layer 2 동급, 720×400).
 *
 * 레이아웃 (docs/host/DESIGN-SNAPSHOT-UX.md §풀스크린 레이아웃):
 *   Row 0      : 메뉴바 (M_anage, 우측 타이틀)
 *   Row 1      : 외곽 박스 상단 ╔═╗
 *   Rows 2..22 : body (좌측 슬롯 리스트 + 수직 분할선 + 우측 디테일 패널)
 *   Row 23     : 외곽 박스 하단 ╚═╝
 *   Row 24     : 핫키 스트립 (정적, 슬롯/포커스 무관)
 *
 * 슬롯 데이터는 현재 mock — T4 에서 \SNAPSHOT\ 디렉토리 실 enumeration 으로
 * 갈아끼움.  액션 (Load/Save/Rename/Delete) 도 placeholder 토스트, T4 에서
 * 엔진 wire.
 */

#include "ui/ui_snapshot.h"
#include "ui/ui.h"          /* ui_is_guest_paused — which key set is the guest's */
#include "ui/ui_draw.h"
#include "ui/ui_palette.h"
#include "ui/layer3_chrome.h"
#include "ui/ui_modal.h"
#include "ui/ui_toast.h"
#include "render/render_ctx.h"
#include "render/surface.h"
#include "render/present.h"
#include "driver/kbd_dev.h"
#include "guest/kbd/i8042.h"   /* §snap-progress — the chord's releases after a Quick op */
#include "driver/input_router.h"
#include "fs/meta.h"
#include "guest/vga/vga_device.h"
#include "tools/pmm.h"
#include "tools/serial.h"
#include "tools/snapshot.h"
#include "tools/tsc.h"

#include <efilib.h>

/* ================================================================== */
/* Layout                                                              */
/* ================================================================== */

/* 화면 폭/높이 = UI_COLS / UI_ROWS (ui_draw.h).  메뉴바/핫키 행은
 * LAYER3_MENUBAR_ROW / LAYER3_HOTKEY_ROW (layer3_chrome.h). */

/* Step 1 (TUI): 라이트블루 캔버스 + 좌측 슬롯 리스트 박스만 그림.
 * 메뉴바·핫키 사이 전 영역이 캔버스, 슬롯 리스트는 그 위에 얹힌
 * 더블라인 에디터 박스.  GUI 요소 (썸네일, 메타, 버튼) 는 step 2
 * 에서 캔버스 오른쪽 빈 영역에 wire — 셀 그리드와 무관한 픽셀 좌표
 * 기반.  진행 모달은 단계 무관 공통. */
#define CANVAS_ROW_FIRST 1
#define CANVAS_ROW_LAST  23

/* BlueL_Top.png 매칭: 두 개의 분리된 더블라인 frame.
 *   (a) Outer frame — 상하단 바 사이 light_blue 캔버스 전체 둘레.
 *       rows 1..23, cols 0..79.
 *   (b) Slot panel inner frame — outer 안쪽에 한 cell 띄워서 들어간
 *       dark_blue 슬롯 박스.  outer 와 겹치지 않음. */
#define LIST_BOX_COL     2
#define LIST_BOX_W       41    /* cols 2..42 */
#define LIST_BOX_ROW     2
#define LIST_BOX_H       21    /* rows 2..22 */

/* 박스 내부 (border 한 칸 안쪽). */
#define LIST_X_FIRST     (LIST_BOX_COL + 1)
#define LIST_X_LAST      (LIST_BOX_COL + LIST_BOX_W - 2)
#define LIST_INNER_W     (LIST_BOX_W - 2)
#define LIST_ROW_FIRST   (LIST_BOX_ROW + 1)
#define LIST_ROW_LAST    (LIST_BOX_ROW + LIST_BOX_H - 2)
#define LIST_VIS_ROWS    (LIST_ROW_LAST - LIST_ROW_FIRST + 1)

/* 슬롯 행 내부 좌표 — "▶" 마커 (LIST_X-1) 가 박스 더블라인 바로 옆,
 * 라벨 (col LIST_X) 가 그 옆.  좌측 패딩 없음 — 빈 슬롯이 너무 sparse 해
 * 보이는 문제 회피. */
#define LIST_X           (LIST_X_FIRST + 1)
#define LIST_W           (LIST_X_LAST - LIST_X + 1)

/* 액션 버튼 (TUI, BlueL_Top.png OK 자리 기준 — 우하단 가로 배치).
 *   Save Here : 항상 표시 (빈 슬롯=신규 저장, 채워진 슬롯=덮어쓰기)
 *   Load      : 채워진 슬롯에서만
 * Body 1 row + shadow 1 row (offset +1,+1).  Rename/Delete 는 핫키 전용. */
#define BTN_ROW           21
#define BTN_SHADOW_ROW    22
#define BTN_RIGHT_COL     75
#define BTN_SAVE_W        11    /* " Save Here " = 9 + 2 cell padding */
#define BTN_LOAD_W        6     /* " Load " = 4 + 2 */
#define BTN_GAP           3

/* GUI 영역 좌표 — cell 그리드와 무관한 자유 배치.  썸네일/메타 모두
 * 2026-05-14 에 왼쪽으로 10 px 이동 + 썸네일 크기 280×120 → 300×130
 * (스크린샷 갤러리의 좁은 패널-미리보기 간격에 미감 맞춤). */
#define GUI_THUMB_X       399
#define GUI_THUMB_Y       47
#define GUI_THUMB_W       300
#define GUI_THUMB_H       130

#define GUI_META_X        403              /* 라벨 시작 x */
#define GUI_META_Y        201              /* 첫 줄 (Saved) y — 썸네일 +10 px 만큼 같이 내림 */
#define GUI_META_VSTEP    UI_CELL_H        /* 줄 간격 = 16 px */
#define GUI_META_COLON_DX (8 * UI_CELL_W)  /* 라벨 시작에서 ": " 까지 offset */
#define GUI_META_VALUE_DX (10 * UI_CELL_W) /* 라벨 시작에서 값 시작까지 offset */

/* ================================================================== */
/* State                                                               */
/* ================================================================== */

typedef struct {
    UINT8       engine_slot;       /* 1..SNAPSHOT_MAX_SLOTS-1 (slot 0 = Quick
                                      reserved, 비노출), 0xFF = empty 슬롯 자리
                                      (저장된 페이로드 없음, 단순 위치).
                                      엔진 path-taking API 전환 후엔 path 가
                                      identity 로 바뀌고 이 필드는 deprecated
                                      예정 (미결 — design doc §미결). */
    BOOLEAN     filled;            /* TRUE = 페이로드 있음, FALSE = empty 자리 */
    BOOLEAN     stale;             /* !compatible — 게스트 HW 구성 불일치로
                                    * load 시 reject (호스트 재빌드는 무관) */
    char        label[40];
    char        size_str[16];
    char        saved_str[24];
    char        ram_str[12];
    char        mode_str[24];          /* "VBE 1600x1200x32" + NUL */
} ss_slot_t;

/* user-facing 행 수 = 엔진 슬롯 상한 (SNAPSHOT_MAX_SLOTS). */
#define SS_MAX_USER_SLOTS  SNAPSHOT_MAX_SLOTS

static ss_slot_t ss_slots[SS_MAX_USER_SLOTS];
static UINT32    ss_slot_count;

/* `[+]` 가상 행 위치 (visible row 0..ss_slot_count).  기본 = end
 * (ss_slot_count).  Move Up/Down (Shift+↑↓) 으로 변경 가능.
 * persistent (\SNAPSHOT\ORDER.TXT 에 보관). */
static UINT32    ss_plus_pos;

/* 0-슬롯 상태에서 callers 가 안전한 default 값을 받도록 sentinel.  filled=FALSE,
 * engine_slot=0xFF, 모든 문자열 비어있음.  draw_thumb / draw_buttons 등 0
 * 슬롯 가드는 별도 (sentinel 만으로 rendering 막진 못함). */
static const ss_slot_t empty_sentinel = {
    .engine_slot = 0xFF,
    .filled      = FALSE,
    .stale       = FALSE,
    .label       = "",
    .size_str    = "",
    .saved_str   = "",
    .ram_str     = "",
    .mode_str    = "",
};

/* 가상 `[+]` 행 = ss_plus_pos.  navigation 범위 ss_slot_count + 1. */
static UINT32 ss_total_slots(void) { return ss_slot_count + 1; }

static BOOLEAN ss_is_plus_row(UINT32 index)
{
    return index == ss_plus_pos;
}

/* visible row index → ss_slots[] array index.  `+` 행 위에선 의미 없음
 * (caller 가 ss_is_plus_row 로 먼저 가드). */
static UINT32 ss_row_to_array(UINT32 visible_idx)
{
    return (visible_idx < ss_plus_pos) ? visible_idx : visible_idx - 1;
}

static const ss_slot_t *ss_slot_at(UINT32 index)
{
    if (ss_is_plus_row(index))     return &empty_sentinel;
    UINT32 a = ss_row_to_array(index);
    if (a >= ss_slot_count)        return &empty_sentinel;
    return &ss_slots[a];
}

/* ================================================================== */
/* Slot enumeration                                                    */
/* ================================================================== */
/*
 * 슬롯 모델 (design doc §불변 §저장소):
 *   - 슬롯 = 항상 채워진 스냅샷.  "빈 슬롯" 개념 폐기 — 번호 보존이
 *     필요했던 모델에서 라벨 식별 모델로 전환 후 의미 사라짐.
 *   - 사용자 멘탈 모델 = "스냅샷 목록" (슬롯 추상화 없음).
 *   - A 키 = Add Snapshot (naming → save), Del = Delete Yes/No, R = Rename.
 *   - 위치는 사용자 관리 (Add 는 현재 선택 뒤에 삽입).
 *   - Manifest = 파일명 직접 매핑.  현재는 엔진 API 가 slot_id 기반이라
 *     과도기적 매핑 사용; path-taking 리팩토링은 별도 미결.
 *
 * 현재 엔진 ↔ user-facing 매핑 (과도기):
 *   engine slot 0     = Quick reserved (핫키 Save/Load 전용).  슬롯 리스트
 *                       비노출, 메뉴바 indicator + Manage > Quick cascade
 *                       (묶음 D) 가 가시 경로.
 *   engine slot 3     = S4 hibernate reserved.  비노출.
 *   engine slot N     = 매핑된 사용자 스냅샷.  enumerate 시 채워진 것만 픽업
 *                       (placeholder 없음).
 */

static void str_copy(char *dst, UINT32 cap, const char *src)
{
    UINT32 i = 0;
    if (!cap) return;
    while (src && src[i] && i < cap - 1) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}

static void format_uint(UINT32 n, char *out, UINT32 cap)
{
    char tmp[12];
    UINT32 tlen = 0;
    if (n == 0) tmp[tlen++] = '0';
    while (n && tlen < sizeof(tmp)) { tmp[tlen++] = '0' + n % 10; n /= 10; }
    UINT32 i = 0;
    while (tlen-- > 0 && i < cap - 1) out[i++] = tmp[tlen];
    out[i] = 0;
}

/* "VBE 1024x768x32" / "VGA 320x200x8" / "Text 80x25" / "WxH" (legacy) /
 * "(unknown)".  out buffer 는 ss_slot_t.mode_str (24 B) 기준 — 최대
 * "VBE 1600x1200x32" (17 B w/ NUL) 까지 안전 수용. */
static void format_mode(UINT8 kind, UINT8 bpp, UINT32 w, UINT32 h,
                        char *out, UINT32 cap)
{
    if (kind == 0 && (w == 0 || h == 0)) {
        str_copy(out, cap, "(unknown)");
        return;
    }

    const char *prefix = "";
    switch (kind) {
    case 1: prefix = "VBE ";  break;   /* VGA_MODE_KIND_VBE */
    case 2: prefix = "VGA ";  break;   /* VGA_MODE_KIND_VGA_GFX */
    case 3: prefix = "Text "; break;   /* VGA_MODE_KIND_VGA_TXT */
    default: prefix = "";     break;   /* legacy snapshot (kind=0): bare WxH */
    }

    UINT32 i = 0;
    while (*prefix && i < cap - 1) out[i++] = *prefix++;

    char wbuf[8], hbuf[8];
    format_uint(w, wbuf, sizeof(wbuf));
    format_uint(h, hbuf, sizeof(hbuf));
    for (UINT32 k = 0; wbuf[k] && i < cap - 1; k++) out[i++] = wbuf[k];
    if (i < cap - 1) out[i++] = 'x';
    for (UINT32 k = 0; hbuf[k] && i < cap - 1; k++) out[i++] = hbuf[k];

    /* BPP suffix — VBE/VGA-gfx 에만.  Text 는 그리는 의미 없음. */
    if (bpp && (kind == 1 || kind == 2)) {
        if (i < cap - 1) out[i++] = 'x';
        char bbuf[6];
        format_uint(bpp, bbuf, sizeof(bbuf));
        for (UINT32 k = 0; bbuf[k] && i < cap - 1; k++) out[i++] = bbuf[k];
    }
    out[i] = 0;
}

static void format_size(UINT64 bytes, char *out, UINT32 cap)
{
    if (bytes == 0) { str_copy(out, cap, "(none)"); return; }
    UINT64 div;
    const char *unit;
    if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
        unit = "GB"; div = 1024ULL * 1024ULL * 1024ULL;
    } else if (bytes >= 1024ULL * 1024ULL) {
        unit = "MB"; div = 1024ULL * 1024ULL;
    } else if (bytes >= 1024ULL) {
        unit = "KB"; div = 1024ULL;
    } else {
        unit = "B";  div = 1ULL;
    }
    UINT32 v = (UINT32)(bytes / div);
    char tmp[12];
    UINT32 tlen = 0;
    if (v == 0) tmp[tlen++] = '0';
    while (v && tlen < sizeof(tmp)) { tmp[tlen++] = '0' + v % 10; v /= 10; }
    UINT32 i = 0;
    while (tlen-- > 0 && i < cap - 1) out[i++] = tmp[tlen];
    if (i < cap - 1) out[i++] = ' ';
    while (*unit && i < cap - 1) out[i++] = *unit++;
    out[i] = 0;
}

static UINT64 slot_file_size(UINT8 engine_slot)
{
    char path[SNAPSHOT_PATH_MAX];
    snapshot_slot_path(engine_slot, path, sizeof(path));
    meta_file_t *f;
    if (meta_open(path, META_MODE_READ, &f) != EFI_SUCCESS) return 0;
    UINT64 sz = meta_size(f);
    meta_close(f);
    return sz;
}

static void fill_slot_meta(ss_slot_t *s, UINT8 engine_slot)
{
    snapshot_metadata_t md;
    EFI_STATUS st = snapshot_peek_metadata(engine_slot, &md);
    if (EFI_ERROR(st) || !md.valid) {
        /* Filled but header rejects (corrupt or older format) — show
         * conservative placeholder.  is_quick 여부는 헤더에 라벨이 없으니
         * 신뢰 못 함 (예전 버그에서 truncate 된 케이스). */
        str_copy(s->label, sizeof(s->label), "(corrupt)");
        format_size(slot_file_size(engine_slot),
                    s->size_str, sizeof(s->size_str));
        str_copy(s->saved_str,   sizeof(s->saved_str),   "(unknown)");
        str_copy(s->ram_str,     sizeof(s->ram_str),     "(unknown)");
        str_copy(s->mode_str,    sizeof(s->mode_str),    "(unknown)");
        s->stale = TRUE;            /* corrupt 도 load 차단 */
        return;
    }

    s->stale = !md.compatible;      /* 게스트 HW 구성 불일치 (재빌드는 무관) */

    /* Saved time — 헤더의 string 그대로.  비어있으면 "(unknown)" placeholder. */
    if (md.saved_time_str[0])
        str_copy(s->saved_str, sizeof(s->saved_str), md.saved_time_str);
    else
        str_copy(s->saved_str, sizeof(s->saved_str), "(unknown)");

    /* Label — 헤더의 실제 라벨이 truth source.  비어있으면 빈 채로 둠
     * (do_save_to 가 새 저장 직후 rename 모드 자동 진입을 트리거).
     * Stale(HW 구성 불일치) 슬롯엔 prefix "[bad] " 로 시각 차별화. */
    char raw_label[40];   /* §snap-name — the file's name is the snapshot's name */
    str_copy(raw_label, sizeof(raw_label), snapshot_slot_name(engine_slot));
    if (s->stale) {
        UINT32 i = 0;
        const char *prefix = "[bad] ";
        while (prefix[i] && i < sizeof(s->label) - 1) {
            s->label[i] = prefix[i]; i++;
        }
        for (UINT32 k = 0; raw_label[k] && i < sizeof(s->label) - 1; k++)
            s->label[i++] = raw_label[k];
        s->label[i] = 0;
    } else {
        str_copy(s->label, sizeof(s->label), raw_label);
    }

    format_size(md.file_size, s->size_str, sizeof(s->size_str));

    /* RAM */
    {
        char rbuf[8];
        format_uint(md.guest_ram_mb, rbuf, sizeof(rbuf));
        UINT32 i = 0;
        for (UINT32 k = 0; rbuf[k] && i < sizeof(s->ram_str) - 1; k++)
            s->ram_str[i++] = rbuf[k];
        const char *unit = " MB";
        for (UINT32 k = 0; unit[k] && i < sizeof(s->ram_str) - 1; k++)
            s->ram_str[i++] = unit[k];
        s->ram_str[i] = 0;
    }

    /* Mode */
    format_mode(md.mode_kind, md.mode_bpp, md.mode_w, md.mode_h,
                s->mode_str, sizeof(s->mode_str));
}

/* forward decl — 묶음 E-2 (ORDER.TXT) 구현 후엔 enumerate 끝에서 호출. */
static void order_idx_apply(void);

static void ss_enumerate(void)
{
    ss_slot_count = 0;
    snapshot_scan();   /* §snap-name — bind slots to SNAPSHOT/*.SNP (renamed · copied in from outside) */

    /* engine slot 1..MAX-1 (skip 0=Quick, 3=hibernate) 채워진 것만. */
    for (UINT8 e = 1; e < SNAPSHOT_MAX_SLOTS; e++) {
        if (e == SNAPSHOT_HIBERNATE_SLOT) continue;
        if (!snapshot_slot_valid(e)) continue;
        if (ss_slot_count >= SS_MAX_USER_SLOTS) break;
        ss_slot_t *s = &ss_slots[ss_slot_count++];
        s->engine_slot = e;
        s->filled      = TRUE;
        fill_slot_meta(s, e);
    }

    /* Default: `+` at end.  ORDER.TXT 가 있으면 reordering + plus_pos
     * 재배치 (E-2 에서 wire). */
    ss_plus_pos = ss_slot_count;
    order_idx_apply();
}

/* ================================================================== */
/* ORDER.TXT persistence — 이름 순서만 (plus 위치는 보관 안 함)           */
/* ================================================================== */
/*
 * 파일 형식 (§snap-name): 스냅샷 이름 (= 파일 이름에서 .SNP 뺀 것) 한 줄에 하나.  목록에 없는
 * 파일 (밖에서 넣은 것) 은 끝에 붙는다.  `+` 위치는 transient 라 파일에 안 남김.
 */

#define ORDER_IDX_PATH    "/SNAPSHOT/ORDER.TXT"

static void order_idx_apply(void)
{
    char buf[SNAPSHOT_MAX_SLOTS * (SNAPSHOT_LABEL_MAX + 2) + 1];
    UINTN sz = 0;
    if (meta_read_file(ORDER_IDX_PATH, buf, sizeof(buf) - 1, &sz) != EFI_SUCCESS)
        return;   /* default 유지: 폴더 순서 + `+` 끝 */
    buf[sz] = 0;

    ss_slot_t tmp[SS_MAX_USER_SLOTS];
    BOOLEAN   used[SS_MAX_USER_SLOTS];
    UINT32    tmp_count = ss_slot_count;
    for (UINT32 i = 0; i < tmp_count; i++) { tmp[i] = ss_slots[i]; used[i] = FALSE; }
    ss_slot_count = 0;

    char *line = buf;
    while (*line) {
        char *nl = line;
        while (*nl && *nl != '\n' && *nl != '\r') nl++;
        char end = *nl;
        *nl = 0;
        for (UINT32 j = 0; line[0] && j < tmp_count; j++) {
            if (used[j]) continue;
            const char *n = snapshot_slot_name(tmp[j].engine_slot);
            UINTN k = 0;
            while (n[k] && n[k] == line[k]) k++;
            if (n[k] == 0 && line[k] == 0) {
                ss_slots[ss_slot_count++] = tmp[j];
                used[j] = TRUE;
                break;
            }
        }
        line = end ? nl + 1 : nl;
    }
    for (UINT32 j = 0; j < tmp_count; j++)
        if (!used[j] && ss_slot_count < SS_MAX_USER_SLOTS)
            ss_slots[ss_slot_count++] = tmp[j];
    ss_plus_pos = ss_slot_count;
}

static void order_idx_write(void)
{
    char buf[SNAPSHOT_MAX_SLOTS * (SNAPSHOT_LABEL_MAX + 2) + 1];
    UINT32 n = 0;
    for (UINT32 i = 0; i < ss_slot_count; i++) {
        const char *nm = snapshot_slot_name(ss_slots[i].engine_slot);
        while (*nm && n + 2 < sizeof(buf)) buf[n++] = *nm++;
        buf[n++] = '\n';
    }
    EFI_STATUS st = meta_write_file(ORDER_IDX_PATH, buf, n);
    if (EFI_ERROR(st)) {
        serial_printf("[ui-snapshot] ORDER.TXT write failed: 0x%lx\n",
                      (UINT64)st);
    }
}

/* Quick (engine slot 0) status — 메뉴바에 한 줄 indicator. */
static void quick_status_str(char *out, UINT32 cap)
{
    if (!snapshot_slot_valid(0)) {
        str_copy(out, cap, "Quick: empty");
        return;
    }
    snapshot_metadata_t md;
    EFI_STATUS st = snapshot_peek_metadata(0, &md);
    if (EFI_ERROR(st) || !md.valid) {
        str_copy(out, cap, "Quick: corrupt");
        return;
    }
    char size_str[16];
    format_size(md.file_size, size_str, sizeof(size_str));
    UINT32 i = 0;
    const char *prefix = md.compatible ? "Quick: " : "Quick: [bad] ";
    while (prefix[i] && i < cap - 1) { out[i] = prefix[i]; i++; }
    for (UINT32 k = 0; size_str[k] && i < cap - 1; k++) out[i++] = size_str[k];
    out[i] = 0;
}

/* 펜딩 액션 — modal 응답을 기다리는 동안 어느 액션 분기일지 기억. */
typedef enum {
    SS_PENDING_NONE = 0,
    SS_PENDING_OVERWRITE,        /* Save Here on filled slot — Yes/No */
    SS_PENDING_LOAD,             /* Load — Yes/No (destructive 확인) */
    SS_PENDING_DELETE,           /* Del — Yes/No confirm */
    SS_PENDING_GUARD_INFO,       /* §pool-gen — the disk-changed explanation; OK → the force confirm */
    SS_PENDING_LOAD_FORCE,       /* §pool-gen — «Restore anyway?» Yes/No */
} ss_pending_op_t;

/* Focus 영역.  ss_state.focus 가 어느 영역에 키 입력을 라우팅할지 결정.
 * Menubar 진입은 묶음 D 의 dropdown infra 와 묶어서 추후 추가. */
typedef enum {
    SS_FOCUS_LIST = 0,
    SS_FOCUS_BUTTON,
} ss_focus_t;

/* Button index — button_focus 가 가리키는 버튼 (focus=BUTTON 일 때만 유효).
 * SS_BTN_LOAD 는 filled 슬롯에서만 보이고 default 버튼. */
#define SS_BTN_LOAD   0
#define SS_BTN_SAVE   1

/* Manage 메뉴 dropdown */
typedef enum {
    DD_ACTION,
    DD_SEPARATOR,
    DD_CASCADE,
} dd_kind_t;

struct dd_menu;
typedef struct {
    dd_kind_t   kind;
    const char *label;        /* SEPARATOR 면 NULL */
    const char *shortcut;     /* 우측 hint, NULL 가능 */
    BOOLEAN   (*is_grayed)(void);
    void      (*on_activate)(void);
    const struct dd_menu *cascade;
} dd_item_t;

typedef struct dd_menu {
    const dd_item_t *items;
    UINT8            n_items;
} dd_menu_t;

typedef enum {
    DD_CLOSED = 0,
    DD_OPEN,
    DD_CASCADE_OPEN,
} dd_state_t;

static struct {
    BOOLEAN              dirty;
    ui_snapshot_exit_t   exit_request;
    UINT32               selected;       /* 0..ss_total_slots()-1 */
    UINT32               scroll_top;     /* 첫 표시 슬롯 인덱스 */

    /* Focus 라우팅 — 키 입력이 슬롯 리스트 / 버튼 영역 어디로 가는지. */
    ss_focus_t           focus;
    UINT8                button_focus;   /* SS_BTN_LOAD or SS_BTN_SAVE */

    /* Modal arbitration — pending_op 로 modal dismiss 후 분기 결정. */
    ss_pending_op_t      pending_op;
    UINT8                pending_engine_slot;
    char                 pending_label[40];

    /* Naming 모드 — Save 전 이름 입력 / Rename 입력 단계.  진행률 모달과
     * 같은 chrome 으로 그려져 Save 흐름은 naming → progress 가 자연스럽게
     * 이어진다.  Rename 흐름은 commit 후 닫힘. */
    BOOLEAN              naming_active;
    BOOLEAN              naming_for_save;       /* TRUE = Save, FALSE = Rename */
    UINT32               naming_target_slot;    /* in-memory slot 인덱스 */
    UINT8                naming_engine_slot;    /* save 시 engine slot id */
    char                 naming_buf[40];
    UINT32               naming_len;
    UINT32               naming_cursor;         /* 0..naming_len; insert position */

    /* Manage 메뉴 dropdown state */
    dd_state_t           dd_state;
    UINT8                dd_main_idx;
    UINT8                dd_cascade_idx;
    const dd_menu_t     *dd_main;       /* 현재 열려있는 main menu (= &manage_menu) */

    /* Save / Load progress.  callback 이 매 chunk 마다 갱신.  modal 그리기
     * 시점에 사용. */
    BOOLEAN              save_in_progress;
    BOOLEAN              load_in_progress;
    BOOLEAN              cancel_requested;
    UINT64               progress_bytes;
    UINT64               progress_total;     /* save: free_at_start, load: file_size */
    /* Quick Save/Load 시 게스트 모드 위에 modal 만 표시.  TRUE 면
     * snap_progress_cb 가 풀스크린 render() 대신 modal-only path 로 가고,
     * ui_layer() 가 RUNNING 위 LAYER_OVERLAY 를 강제하며, hypervisor_surface
     * 의 used 가 modal rect 로 좁혀짐. */
    BOOLEAN              quick_progress_active;
} ss_state;

/* ================================================================== */
/* Guest framebuffer capture (T2)                                       */
/* ================================================================== */
/*
 * SNAPSHOT 진입 직전 게스트 surface 의 used_rect 영역만 packed 으로 보관.
 * 현재 단계에선 mock filled 슬롯들의 thumb 미리보기로 사용 (그들의 saved
 * thumb 이 아직 없으므로 시각 placeholder).  T4 에선 실 슬롯 thumb 을
 * payload 에서 읽어 별도 버퍼에 보관.  이 buffer 는 Save 시 thumbnail
 * 소스로만 사용 (빈 슬롯 미리보기 표시는 안 함 — 빈/채움 구분 강화).
 *
 * Pre-VM 진입 차단: SNAPSHOT 으로 들어오는 유일한 경로는 Layer 1 메뉴
 * (ACTIVE) 의 활성화이고, Layer 1 자체가 BOOT/Pre-VM 에선 호출되지 않는다.
 * Setup 의 Tools > Manage Snapshots 진입 경로 wire 시 (T4+) 별도 가드 추가.
 */
static UINT32 *capture_pixels;
static UINT32  capture_w;
static UINT32  capture_h;

static void capture_guest_surface(void)
{
    capture_w = capture_h = 0;
    if (!guest_surface.pixels) return;

    UINT32 w = guest_surface.used.w;
    UINT32 h = guest_surface.used.h;
    if (w == 0 || h == 0) return;
    if (w > GUEST_SURFACE_W || h > GUEST_SURFACE_H) return;

    if (!capture_pixels) {
        UINTN bytes = (UINTN)GUEST_SURFACE_W * GUEST_SURFACE_H * sizeof(UINT32);
        UINTN pages = (bytes + EFI_PAGE_SIZE - 1) / EFI_PAGE_SIZE;
        UINT64 pa = pmm_alloc_pages(pages);
        if (!pa) {
            serial_printf("[ui-snapshot] capture buffer alloc failed (%d pages)\n",
                          (INT64)pages);
            capture_pixels = NULL;
            return;
        }
        capture_pixels = (UINT32 *)(UINTN)pa;
    }

    UINT32 used_x = guest_surface.used.x;
    UINT32 used_y = guest_surface.used.y;
    UINTN  row_bytes = (UINTN)w * sizeof(UINT32);
    for (UINT32 r = 0; r < h; r++) {
        UINT32 *src = guest_surface.pixels +
                      (UINTN)(used_y + r) * guest_surface.stride + used_x;
        UINT32 *dst = capture_pixels + (UINTN)r * w;
        CopyMem(dst, src, row_bytes);
    }

    capture_w = w;
    capture_h = h;
    serial_printf("[ui-snapshot] captured guest %dx%d\n",
                  (INT64)w, (INT64)h);
}

/* ================================================================== */
/* Thumbnail — pending (Save 직전 build) + cache (selected slot)        */
/* ================================================================== */
/*
 * Save 직전에 capture (UINT32 packed, capture_w × capture_h) 를 thumb
 * fixed dim (SNAPSHOT_THUMB_W × H) 안에 letterbox 다운스케일 → packed
 * RGB888 → snapshot_set_pending_thumb 으로 엔진에 넘김.  엔진이 payload
 * 끝에 박는다.
 *
 * 디테일 패널 표시 시 selected 슬롯의 thumb 을 peek (RGB888 packed) 후
 * UINT32 packed 으로 decode 해서 cache.  같은 슬롯 reselected 동안 cache
 * hit 으로 disk read skip.
 */
static UINT8  thumb_pending_buf[SNAPSHOT_THUMB_MAX_BYTES];   /* save 빌드용 */
static UINT32 thumb_pending_w;
static UINT32 thumb_pending_h;
static UINT8  thumb_raw_buf[SNAPSHOT_THUMB_MAX_BYTES];       /* peek 임시 */
static UINT32 cached_thumb_pixels[SNAPSHOT_THUMB_MAX_W * SNAPSHOT_THUMB_MAX_H];
/* cached_thumb_engine_slot 의 의미: "가장 최근에 load_thumb_for_slot 이
 * 시도한 슬롯".  성공/실패 무관하게 시도 직후 갱신.  valid 가 그 시도의
 * 결과를 별도로 보유 — 시도했지만 thumb 부재 (pre-VM 저장본 등) 케이스를
 * "아직 시도 안 함" 과 구분해 draw_thumb 가 placeholder 를 적절히 선택. */
#define CACHED_THUMB_SLOT_NONE   0xFFu
static UINT8   cached_thumb_engine_slot = CACHED_THUMB_SLOT_NONE;
static BOOLEAN cached_thumb_valid;
static UINT32  cached_thumb_w;
static UINT32  cached_thumb_h;

/* 무효화 — Save / Delete / Rename / 재진입 후.  engine_slot 도 NONE 으로
 * 되돌려야 같은 슬롯에 대한 다음 호출이 "이미 시도 끝" 으로 잘못 단축
 * 평가되는 일이 없음. */
static void invalidate_thumb_cache(void)
{
    cached_thumb_valid       = FALSE;
    cached_thumb_engine_slot = CACHED_THUMB_SLOT_NONE;
}

/* selected 슬롯이 가리키는 engine slot 의 thumb 을 cache.  실패 시 valid
 * 만 FALSE — engine_slot 은 갱신해 "시도 끝, 부재" 상태로 기록. */
static void load_thumb_for_slot(UINT8 engine_slot)
{
    if (cached_thumb_engine_slot == engine_slot) return;
    UINT64 t0 = tsc_rdtsc();
    UINT32 w = 0, h = 0;
    EFI_STATUS st = snapshot_peek_thumb(engine_slot, thumb_raw_buf, &w, &h);
    cached_thumb_engine_slot = engine_slot;
    if (EFI_ERROR(st) || w == 0 || h == 0) {
        cached_thumb_valid = FALSE;
        serial_printf("[ui-snapshot] thumb absent slot %d (status 0x%lx)\n",
                      (INT64)engine_slot, (UINT64)st);
        return;
    }
    UINT64 t_read = tsc_rdtsc();
    /* RGB888 packed → UINT32 0x00RRGGBB.  실 사이즈만 decode (w*h pixels). */
    UINTN n = (UINTN)w * h;
    for (UINTN i = 0; i < n; i++) {
        UINT8 r = thumb_raw_buf[i * 3 + 0];
        UINT8 g = thumb_raw_buf[i * 3 + 1];
        UINT8 b = thumb_raw_buf[i * 3 + 2];
        cached_thumb_pixels[i] = ((UINT32)r << 16) | ((UINT32)g << 8) | b;
    }
    UINT64 t_dec = tsc_rdtsc();
    serial_printf("[ui-snapshot] thumb load slot %d: %dx%d, peek=%d us decode=%d us\n",
                  (INT64)engine_slot, (INT64)w, (INT64)h,
                  (INT64)tsc_to_us(t_read - t0),
                  (INT64)tsc_to_us(t_dec - t_read));
    cached_thumb_w = w;
    cached_thumb_h = h;
    cached_thumb_valid = TRUE;
}

/* capture (UINT32 packed) 를 MAX 안에 fit 하는 source aspect 사이즈로
 * 다운스케일 + packed RGB888 로 thumb_pending_buf 에 저장.  letterbox
 * padding 없음 — file 자체는 source aspect 그대로 (위아래 검정 X).
 * 표시 시점에 detail box 안에서 fitting 시 좌우/위아래 padding 발생할 수
 * 있지만 그건 view layer 의 일. */
static void build_pending_thumb(void)
{
    thumb_pending_w = thumb_pending_h = 0;
    if (!capture_pixels || capture_w == 0 || capture_h == 0) return;

    UINT32 max_w = SNAPSHOT_THUMB_MAX_W, max_h = SNAPSHOT_THUMB_MAX_H;
    UINT32 src_w = capture_w, src_h = capture_h;
    UINT32 dst_w, dst_h;
    if ((UINT64)src_w * max_h > (UINT64)max_w * src_h) {
        /* width-bound — src 가 max 의 aspect 보다 더 wide */
        dst_w = max_w;
        dst_h = (UINT32)(((UINT64)max_w * src_h) / src_w);
    } else {
        dst_h = max_h;
        dst_w = (UINT32)(((UINT64)max_h * src_w) / src_h);
    }
    if (dst_w == 0) dst_w = 1;
    if (dst_h == 0) dst_h = 1;

    /* Sample directly to dst size — no padding rows/cols. */
    for (UINT32 dy = 0; dy < dst_h; dy++) {
        UINT32 sy = (UINT32)(((UINT64)dy * src_h) / dst_h);
        const UINT32 *src_row = capture_pixels + (UINTN)sy * src_w;
        UINT8 *dst_row = thumb_pending_buf + (UINTN)dy * dst_w * 3;
        for (UINT32 dx = 0; dx < dst_w; dx++) {
            UINT32 sx = (UINT32)(((UINT64)dx * src_w) / dst_w);
            UINT32 px = src_row[sx] & 0x00FFFFFFu;
            dst_row[dx * 3 + 0] = (UINT8)((px >> 16) & 0xFF);
            dst_row[dx * 3 + 1] = (UINT8)((px >> 8)  & 0xFF);
            dst_row[dx * 3 + 2] = (UINT8)( px        & 0xFF);
        }
    }
    thumb_pending_w = dst_w;
    thumb_pending_h = dst_h;
}

/* ================================================================== */
/* Helpers                                                             */
/* ================================================================== */

/* ↑↓/PageUp/PageDn 으로 selected 가 변하면 scroll_top 도 업데이트 — 항상
 * selected 가 [scroll_top, scroll_top + LIST_VIS_ROWS) 범위에 들어가도록. */
static void clamp_scroll(void)
{
    UINT32 total = ss_total_slots();
    UINT32 vis   = LIST_VIS_ROWS;

    /* 0 슬롯 — selection/scroll 모두 0 으로 초기화 (underflow 회피). */
    if (total == 0) {
        ss_state.selected   = 0;
        ss_state.scroll_top = 0;
        return;
    }

    if (ss_state.selected >= total) ss_state.selected = total - 1;

    /* selected 위에 있으면 그쪽으로 스크롤. */
    if (ss_state.selected < ss_state.scroll_top)
        ss_state.scroll_top = ss_state.selected;
    /* selected 가 가시 범위 아래로 떨어지면 끌어올림. */
    if (ss_state.selected >= ss_state.scroll_top + vis)
        ss_state.scroll_top = ss_state.selected - vis + 1;
    /* 리스트가 vis 보다 짧으면 scroll_top = 0. */
    if (total <= vis) ss_state.scroll_top = 0;
}

/* 정수를 십진수 문자열로 buf 에 채우고 길이 반환.  음수 미지원. */
static UINT32 itoa_u(UINT32 n, char *buf, UINT32 cap)
{
    char tmp[16];
    UINT32 tlen = 0;
    if (n == 0) tmp[tlen++] = '0';
    while (n && tlen < sizeof(tmp)) {
        tmp[tlen++] = '0' + (n % 10);
        n /= 10;
    }
    UINT32 out = 0;
    while (tlen-- > 0 && out < cap - 1) buf[out++] = tmp[tlen];
    buf[out] = '\0';
    return out;
}

/* ================================================================== */
/* Render — outer frame                                                */
/* ================================================================== */

static void draw_menubar(surface_t *s)
{
    layer3_topbar_begin(s);
    layer3_topbar_slot(s, 1, "M", "anage");

    /* Quick status indicator — 메뉴바 가운데.  Quick 슬롯 가시화 유일 경로
     * (조작 경로는 Manage > Quick cascade — 별개 infra, 묶음 D).
     * 색은 CGA_LIGHT_CYAN (info 컨벤션) — 본문 SELECT_BG 와 우연 일치하나
     * 의미는 다른 도메인이라 별도. */
    char qbuf[48];
    quick_status_str(qbuf, sizeof(qbuf));
    ui_draw_string(s, 10, LAYER3_MENUBAR_ROW, qbuf,
                   CGA_LIGHT_CYAN, UI_PAL_TOPBAR_BG);

    layer3_topbar_title(s, "Snapshot Manager");
}

static void draw_outer_canvas(surface_t *s)
{
    layer3_gui_canvas_full(s, CANVAS_ROW_FIRST, CANVAS_ROW_LAST);
}

static void draw_list_panel_frame(surface_t *s)
{
    layer3_inner_body_box(s, LIST_BOX_COL, LIST_BOX_ROW,
                          LIST_BOX_W, LIST_BOX_H);
}

static void draw_hotkey_strip(surface_t *s)
{
    /* 정적 strip — 슬롯 상태/포커스 위치와 무관 (design doc §풀스크린
     * 레이아웃).  Load/Save Here 는 버튼이 광고하므로 strip 에서 제거.
     *   F1 Help   F10 Menu   Enter Load   R Rename   Del Delete
     * 우측 정렬 Alt-X Exit. */
    layer3_botbar_begin(s);
    layer3_botbar_slot(s, 1,  "F1",    "Help");
    layer3_botbar_slot(s, 10, "F10",   "Menu");
    layer3_botbar_slot(s, 20, "Enter", "Load");
    layer3_botbar_slot(s, 32, "R",     "Rename");
    layer3_botbar_slot(s, 42, "Del",   "Delete");
    /* "Add Snapshot" 별도 키 없음 — `[+]` 행 직접 선택 후 Enter. */
    layer3_botbar_esc_exit(s);
}

/* Focus 헬퍼 forward decls — draw_slot_row 가 list_has_focus() 를 참조. */
static BOOLEAN list_has_focus(void);

/* ================================================================== */
/* Render — list                                                       */
/* ================================================================== */

static void draw_slot_row(surface_t *s, UINT32 row,
                          UINT32 slot_index, BOOLEAN is_selected)
{
    const ss_slot_t *slot = ss_slot_at(slot_index);

    /* 행 배경 + fg — dual-highlight (picker 컨벤션 일관, design doc
     * §포커스 모델):
     *   active  (selected + focus=LIST)   : LIGHT_CYAN / BLACK
     *   passive (selected + focus=BUTTON) : LIGHT_GRAY / BLACK
     *   비선택                              : BLUE / WHITE (main), DIM (suffix)
     * 선택 행에서는 main 과 dim 색을 한 가지로 통일 (BLACK on hilite). */
    BOOLEAN active  = is_selected && list_has_focus();
    BOOLEAN passive = is_selected && !list_has_focus();
    UINT32 bg, fg_main, fg_dim;
    if (active) {
        bg = UI_PAL_SELECT_BG;        /* LIGHT_CYAN */
        fg_main = UI_PAL_SELECT_TEXT; /* BLACK */
        fg_dim  = UI_PAL_SELECT_TEXT;
    } else if (passive) {
        bg = CGA_LIGHT_GRAY;
        fg_main = CGA_BLACK;
        fg_dim  = CGA_BLACK;
    } else {
        bg = UI_PAL_BODY_BG;          /* BLUE */
        fg_main = UI_PAL_BODY_TEXT;   /* WHITE — "Slot N" + 라벨 */
        fg_dim  = UI_PAL_BODY_DIM;    /* LIGHT_GRAY — suffix `- size -` / `- empty -` */
    }

    /* 박스 내부 폭 (좌·우 더블라인 ║ 안쪽) 만 채움. */
    ui_fill_rect(s, LIST_X_FIRST * UI_CELL_W, row * UI_CELL_H,
                 LIST_INNER_W * UI_CELL_W, UI_CELL_H, bg);

    /* "▶" 마커 또는 공백 (선택 행에만). */
    UINT32 col = LIST_X;
    if (is_selected) {
        ui_draw_char(s, (col - 1) * UI_CELL_W, row * UI_CELL_H,
                     0x10, fg_main, bg);
    }
    /* "Slot N" prefix 폐기 — 모든 행에 똑같이 붙는 문자열 + 번호는 미감
     * 분산.  사용자는 라벨로 식별, 번호 자체는 위치(자리)라 의미 약함.
     * 라벨 시작 = LIST_X 직위. */
    UINT32 label_start = col;
    (void)slot_index;

    /* Suffix 빌드 — "  <size> " (filled) / "  empty " (empty).  좌측 2-space
     * 는 라벨과의 갭, 우측 1-space 는 패널 우측 끝 공백 확보. */
    char  suffix[24];
    UINT32 sfx_len = 0;
    suffix[sfx_len++] = ' ';
    suffix[sfx_len++] = ' ';
    if (slot->filled) {
        for (UINT32 i = 0; slot->size_str[i] && sfx_len < sizeof(suffix) - 2; i++)
            suffix[sfx_len++] = slot->size_str[i];
    } else {
        const char *e = "(empty)";
        for (UINT32 i = 0; e[i] && sfx_len < sizeof(suffix) - 2; i++)
            suffix[sfx_len++] = e[i];
    }
    suffix[sfx_len++] = ' ';
    suffix[sfx_len]   = 0;

    /* Suffix 우측 정렬 — 우측 끝 셀이 padding 공백 차지 (사이즈 텍스트는
     * LIST_X_LAST-1 셀에서 끝남). */
    UINT32 suffix_col = (LIST_X_LAST + 1) - sfx_len;
    ui_draw_string(s, suffix_col, row, suffix, fg_dim, bg);

    /* 라벨 — label_start ~ suffix_col - 1 사이.  suffix 의 좌측 2-space 가
     * 자연 갭이라 추가 -1 안 빼도 됨.  길면 잘림. */
    if (slot->label[0] && suffix_col > label_start) {
        UINT32 max_label = suffix_col - label_start;
        UINT32 px = label_start * UI_CELL_W;
        UINT32 py = row * UI_CELL_H;
        UINT32 drawn = 0;
        for (const char *p = slot->label; *p && drawn < max_label; p++) {
            ui_draw_char(s, px + drawn * UI_CELL_W, py, (UINT8)*p, fg_main, bg);
            drawn++;
        }
    }
}

/* `[+]` 가상 행 — 슬롯 리스트 끝에 항상 1개.  Enter 시 Add Snapshot.
 * 좌측 정렬 `[+]`, 평소 dim, 선택 시 행 색에 맞게.  suffix 없음. */
static void draw_plus_row(surface_t *s, UINT32 row, BOOLEAN is_selected)
{
    BOOLEAN active  = is_selected && list_has_focus();
    BOOLEAN passive = is_selected && !list_has_focus();
    UINT32 bg, fg;
    if (active) {
        bg = UI_PAL_SELECT_BG;     fg = UI_PAL_SELECT_TEXT;
    } else if (passive) {
        bg = CGA_LIGHT_GRAY;       fg = CGA_BLACK;
    } else {
        bg = UI_PAL_BODY_BG;       fg = UI_PAL_BODY_DIM;
    }
    ui_fill_rect(s, LIST_X_FIRST * UI_CELL_W, row * UI_CELL_H,
                 LIST_INNER_W * UI_CELL_W, UI_CELL_H, bg);
    UINT32 col = LIST_X;
    if (is_selected) {
        ui_draw_char(s, (col - 1) * UI_CELL_W, row * UI_CELL_H,
                     0x10, fg, bg);
    }
    ui_draw_string(s, col, row, "[+]", fg, bg);
}

static void draw_slot_list(surface_t *s)
{
    UINT32 total = ss_total_slots();   /* = ss_slot_count + 1 ([+] 포함) */
    UINT32 vis   = LIST_VIS_ROWS;

    /* 가시 범위 행들 그리기.  채워진 슬롯 → draw_slot_row, `+` 행 →
     * draw_plus_row, 그 외 (가시 영역 남는 부분) → BG 클리어. */
    for (UINT32 i = 0; i < vis; i++) {
        UINT32 idx = ss_state.scroll_top + i;
        UINT32 row = LIST_ROW_FIRST + i;
        if (idx >= total) {
            ui_fill_rect(s, LIST_X_FIRST * UI_CELL_W, row * UI_CELL_H,
                         LIST_INNER_W * UI_CELL_W, UI_CELL_H,
                         UI_PAL_BODY_BG);
            continue;
        }
        BOOLEAN sel = (idx == ss_state.selected);
        if (ss_is_plus_row(idx)) draw_plus_row(s, row, sel);
        else                      draw_slot_row(s, row, idx, sel);
    }

    /* 우상단 카운터 — 박스 상단 더블라인 위에 덮어쓰기 (TV window title
     * widget 풍).  스크롤 가능할 때만. */
    if (total > vis) {
        char buf[16];
        UINT32 i = 0;
        i += itoa_u(ss_state.selected + 1, buf + i, sizeof(buf) - i);
        if (i + 3 < sizeof(buf)) { buf[i++] = ' '; buf[i++] = '/'; buf[i++] = ' '; }
        i += itoa_u(total, buf + i, sizeof(buf) - i);
        buf[i] = '\0';

        UINT32 blen = ui_strwidth_cells(buf);
        UINT32 cx   = LIST_X_LAST - blen + 1;
        UINT32 cy   = LIST_BOX_ROW;
        ui_draw_string(s, cx, cy, buf, CGA_LIGHT_CYAN, UI_PAL_BODY_BG);
    }
}

/* ================================================================== */
/* Render — 액션 버튼                                                   */
/* ================================================================== */

/* TV 풍 버튼 렌더.  accent_idx = label 내 accent 글자 위치 (0-based, 255 면
 * accent 없음).  focused = 키보드 포커스 받았는지 (색 invert).  is_default
 * = 디폴트 버튼 (Enter 활성화 대상) 이면 좌우에 chevron `►◄` 그림. */
static void draw_button(surface_t *s, UINT32 col, UINT32 w, const char *text,
                        UINT8 accent_idx, BOOLEAN focused, BOOLEAN is_default)
{
    UINT32 bg        = focused ? UI_PAL_BUTTON_FOCUS_BG
                                : UI_PAL_BUTTON_BG;
    UINT32 text_fg   = focused ? UI_PAL_BUTTON_FOCUS_TEXT
                                : UI_PAL_BUTTON_TEXT;
    UINT32 accent_fg = focused ? UI_PAL_BUTTON_FOCUS_HOTKEY
                                : UI_PAL_BUTTON_HOTKEY;

    /* Body fill. */
    ui_fill_rect(s, col * UI_CELL_W, BTN_ROW * UI_CELL_H,
                 w * UI_CELL_W, UI_CELL_H, bg);

    /* Label 가운데 정렬 + accent 글자만 다른 색으로 덮어 그림. */
    UINT32 tlen = ui_strwidth_cells(text);
    UINT32 tcol = col + (w - tlen) / 2;
    for (UINT32 i = 0; i < tlen; i++) {
        UINT32 fg = (i == accent_idx) ? accent_fg : text_fg;
        ui_draw_char(s, (tcol + i) * UI_CELL_W, BTN_ROW * UI_CELL_H,
                     (UINT8)text[i], fg, bg);
    }

    /* TV 그림자 — 버튼보다 반칸 아래 / 한칸 오른쪽으로 오프셋.  CP437
     * half-block 두 종류 사용해서 셀 내 절반만 dark. */
    ui_draw_char(s, (col + w) * UI_CELL_W, BTN_ROW * UI_CELL_H,
                 0xDC, UI_PAL_BUTTON_SHADOW, UI_PAL_GUI_BG);
    for (UINT32 i = 1; i <= w; i++) {
        ui_draw_char(s, (col + i) * UI_CELL_W, BTN_SHADOW_ROW * UI_CELL_H,
                     0xDF, UI_PAL_BUTTON_SHADOW, UI_PAL_GUI_BG);
    }

    /* Default 버튼 chevron `►` `◄` — 버튼 양옆 1 cell 에 GUI_BG 위 배치.
     * focus 여부와 독립 (default 는 영구 마커).  CP437 0x10=►, 0x11=◄. */
    if (is_default) {
        if (col >= 1) {
            ui_draw_char(s, (col - 1) * UI_CELL_W, BTN_ROW * UI_CELL_H,
                         0x10, CGA_BLACK, UI_PAL_GUI_BG);
        }
        ui_draw_char(s, (col + w + 1) * UI_CELL_W, BTN_ROW * UI_CELL_H,
                     0x11, CGA_BLACK, UI_PAL_GUI_BG);
    }
}

static UINT32 save_btn_col(void)
{
    return BTN_RIGHT_COL - BTN_SAVE_W + 1;
}

static UINT32 load_btn_col(void)
{
    return save_btn_col() - BTN_GAP - BTN_LOAD_W;
}

static BOOLEAN load_btn_visible(void)
{
    if (ss_is_plus_row(ss_state.selected)) return FALSE;
    const ss_slot_t *slot = ss_slot_at(ss_state.selected);
    return slot->filled;
}

/* 현재 슬롯 상태에서 보이는 버튼 개수.  `+` 행 = 0 (Save Here 도 없음).
 * 채워진 슬롯 = 2 (Load + Save Here). */
static UINT32 visible_btn_count(void)
{
    if (ss_is_plus_row(ss_state.selected)) return 0;
    return load_btn_visible() ? 2 : 1;
}

/* Focus 이동 헬퍼.  dirty 플래그 동시 마킹. */
static void focus_to_button(void)
{
    if (visible_btn_count() == 0) return;
    ss_state.focus = SS_FOCUS_BUTTON;
    /* 슬롯이 filled 면 default 버튼 (Load) 부터, empty 면 Save Here 만 가능. */
    ss_state.button_focus = load_btn_visible() ? SS_BTN_LOAD : SS_BTN_SAVE;
    ss_state.dirty = TRUE;
}

static void focus_to_list(void)
{
    ss_state.focus = SS_FOCUS_LIST;
    ss_state.dirty = TRUE;
}

/* Focus 가 LIST 에 있을 때 슬롯이 active highlight (포커스 받음).
 * BUTTON 에 있으면 passive (선택 기억은 유지). */
static BOOLEAN list_has_focus(void) { return ss_state.focus == SS_FOCUS_LIST; }

static void draw_buttons(surface_t *s)
{
    /* `+` 행 선택 시 = 버튼 영역 비움 (action 대상 스냅샷 없음). */
    if (ss_is_plus_row(ss_state.selected)) return;

    BOOLEAN focus_on_btn = (ss_state.focus == SS_FOCUS_BUTTON);
    BOOLEAN load_vis     = load_btn_visible();
    BOOLEAN save_focused = focus_on_btn &&
                           (ss_state.button_focus == SS_BTN_SAVE || !load_vis);
    BOOLEAN load_focused = focus_on_btn && load_vis &&
                           ss_state.button_focus == SS_BTN_LOAD;

    /* "Save Here" 의 accent = `S` (index 0). */
    draw_button(s, save_btn_col(), BTN_SAVE_W, "Save Here",
                0 /*accent_idx*/, save_focused, FALSE /*is_default*/);

    if (load_vis) {
        /* "Load" 의 accent = `L` (index 0).  filled 슬롯에서 default. */
        draw_button(s, load_btn_col(), BTN_LOAD_W, "Load",
                    0 /*accent_idx*/, load_focused, TRUE /*is_default*/);
    }
}

/* ================================================================== */
/* Render — GUI 영역 (썸네일 / 메타)                                    */
/* ================================================================== */
/*
 * 셀 그리드와 무관한 픽셀 좌표 자유 배치.  ui_draw_image_letterbox +
 * ui_draw_string_px 기반.  좌표 상수는 GUI_THUMB_* / GUI_META_*.
 */

static void draw_thumb(surface_t *s)
{
    /* `+` 행 = 썸네일 영역 비움 (action 대상 스냅샷 없음). */
    if (ss_is_plus_row(ss_state.selected)) return;

    const ss_slot_t *slot = ss_slot_at(ss_state.selected);

    /* 빈 슬롯 = 우측 패널 통째로 비움 (메타 5 행 생략과 같은 결).  채울
     * 페이로드가 없으니 박스/placeholder 도 안 그림 — 슬롯 상태 시그널은
     * 좌측 리스트의 `(empty)` dim 라벨이 담당. */
    if (!slot->filled) return;

    const UINT32 *src = NULL;
    UINT32 sw = 0, sh = 0;

    if (!slot->stale) {
        /* disk peek 은 ms 단위라 idle defer 가 필요 없음 — 매 frame 직접
         * 호출.  같은 슬롯 재호출은 load_thumb_for_slot 의 early-return
         * 가 disk I/O 를 skip 한다. */
        load_thumb_for_slot(slot->engine_slot);
        if (cached_thumb_valid &&
            cached_thumb_engine_slot == slot->engine_slot) {
            src = cached_thumb_pixels;
            sw  = cached_thumb_w;
            sh  = cached_thumb_h;
        }
    }

    /* 빈 영역 + letterbox 모두 검정 (썸네일 박스의 자연색).  src=NULL 이면
     * 전체 검정 + placeholder 텍스트. */
    ui_draw_image_letterbox(s,
                            GUI_THUMB_X, GUI_THUMB_Y,
                            GUI_THUMB_W, GUI_THUMB_H,
                            src, sw, sh,
                            CGA_BLACK);

    if (!src) {
        /* Filled 슬롯인데 src 없음 — 세 경우:
         *   - stale                                    → "[incompatible]"
         *   - 시도 끝, thumb 부재 (pre-VM 저장 등)     → 검정 그대로 (텍스트 X)
         *     실제로 저장 시점 화면이 검정 (부팅 로고 → SeaBIOS 전이 직후) 였던
         *     것의 정직한 표현 — placeholder 메시지보다 적합.
         *   - 아직 시도 전 (idle defer 100 ms 윈도우)  → "loading..."
         */
        const char *msg = NULL;
        if (slot->stale) {
            msg = "[incompatible]";
        } else if (cached_thumb_engine_slot != slot->engine_slot) {
            msg = "loading...";
        }
        if (msg) {
            UINT32 mlen_px = ui_strwidth_cells(msg) * UI_CELL_W;
            UINT32 mx = GUI_THUMB_X + (GUI_THUMB_W - mlen_px) / 2;
            UINT32 my = GUI_THUMB_Y + (GUI_THUMB_H - UI_CELL_H) / 2;
            ui_draw_string_px(s, mx, my, msg, CGA_LIGHT_GRAY, CGA_BLACK);
        }
    }
}

static void draw_meta_line(surface_t *s, UINT32 line_idx,
                           const char *label, const char *value)
{
    UINT32 y = GUI_META_Y + line_idx * GUI_META_VSTEP;

    /* 라벨 + 콜론은 항상 동일 밝기.  값만 채워졌을 때 표시. */
    ui_draw_string_px(s, GUI_META_X, y, label, UI_PAL_GUI_TEXT, UI_PAL_GUI_BG);
    ui_draw_string_px(s, GUI_META_X + GUI_META_COLON_DX, y, ":",
                      UI_PAL_GUI_TEXT, UI_PAL_GUI_BG);
    if (value && value[0]) {
        ui_draw_string_px(s, GUI_META_X + GUI_META_VALUE_DX, y, value,
                          UI_PAL_GUI_TEXT, UI_PAL_GUI_BG);
    }
}

static void draw_meta(surface_t *s)
{
    /* `+` 행 = 메타 영역 비움.  채워진 슬롯만 메타 5 행 표시. */
    if (ss_is_plus_row(ss_state.selected)) return;

    const ss_slot_t *slot = ss_slot_at(ss_state.selected);
    if (!slot->filled) return;

    draw_meta_line(s, 0, "Saved",   slot->saved_str);
    draw_meta_line(s, 1, "RAM",     slot->ram_str);
    draw_meta_line(s, 2, "Mode",    slot->mode_str);
    draw_meta_line(s, 3, "Size",    slot->size_str);
}

/* ================================================================== */
/* Render — entry                                                      */
/* ================================================================== */

static void draw_progress_modal(surface_t *s);   /* forward — body 아래쪽 */
static void draw_naming_modal(surface_t *s);     /* forward — body 아래쪽 */
static void draw_manage_dropdown(surface_t *s);  /* forward — body 아래쪽 */

static void render(void)
{
    surface_t *s = &hypervisor_surface;
    if (!s->pixels) return;

    surface_clear(s, UI_PAL_GUI_BG);
    draw_menubar(s);
    draw_outer_canvas(s);
    draw_list_panel_frame(s);
    draw_slot_list(s);
    draw_thumb(s);
    draw_meta(s);
    draw_buttons(s);
    draw_hotkey_strip(s);
    /* Manage dropdown (메뉴바 직하).  modal / naming 보다 먼저 그려서
     * dropdown 위에 모달이 덮이도록.  실제로는 동시 활성 안 됨. */
    draw_manage_dropdown(s);

    /* Naming 모달 (Save 전 이름 입력 / Rename) — progress 모달과 같은 chrome
     * 으로 그려 자연스럽게 전환.  같은 프레임에 둘 다 그릴 수 없으니 동시
     * 활성 불가 (Save 흐름 = 먼저 naming → 닫히고 progress 시작). */
    if (ss_state.naming_active)
        draw_naming_modal(s);
    else
        draw_progress_modal(s);

    s->used.x = 0;
    s->used.y = 0;
    s->used.w = UI_COLS * UI_CELL_W;
    s->used.h = UI_ROWS * UI_CELL_H;
    s->dirty  = s->used;
}

/* ================================================================== */
/* Key handling                                                        */
/* ================================================================== */

static void on_navigate(INT32 delta)
{
    UINT32 total = ss_total_slots();
    INT32  next  = (INT32)ss_state.selected + delta;
    if (next < 0) next = 0;
    if (next >= (INT32)total) next = (INT32)total - 1;
    ss_state.selected = (UINT32)next;
    clamp_scroll();
    ss_state.dirty = TRUE;
}

static void after_action_re_enumerate(void)
{
    ss_enumerate();
    invalidate_thumb_cache();
    UINT32 total = ss_total_slots();
    if (ss_state.selected >= total)
        ss_state.selected = total - 1;
    clamp_scroll();
    ss_state.dirty = TRUE;
}

/* ================================================================== */
/* Progress modal (Save / Load)                                         */
/* ================================================================== */
/*
 * 진행바 + 사이즈 카운터 + Cancel 버튼 — design doc §Save 흐름 §Progress
 * 박스.  callback 이 진행 상황 갱신 + Esc 검사 + 화면 재드로우.  callback
 * 은 ui_tick 안에서 호출되어 lock 잡힌 상태이지만 present_force_in_callback
 * 가 reentrant 우회.
 */

#define PROGRESS_BOX_W   40   /* cells */
#define PROGRESS_BOX_H   8

/* 진행률 모달 카운터용 사이즈 포맷.  KB ≤ ~1 MB / MB ≤ ~1 GB / GB.
 * format_size 와 비슷하나 0 bytes 도 "0 KB" 로 표기 (시작 시점 표시) +
 * sub-KB 단위 (B) 안 씀 (모달 폭 일관). */
static void format_progress_size(UINT64 bytes, char *out, UINT32 cap)
{
    UINT64 div;
    const char *unit;
    if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
        unit = "GB"; div = 1024ULL * 1024ULL * 1024ULL;
    } else if (bytes >= 1024ULL * 1024ULL) {
        unit = "MB"; div = 1024ULL * 1024ULL;
    } else {
        unit = "KB"; div = 1024ULL;
    }
    UINT32 v = (UINT32)(bytes / div);
    char tmp[12]; UINT32 tlen = 0;
    if (v == 0) tmp[tlen++] = '0';
    while (v && tlen < sizeof(tmp)) { tmp[tlen++] = '0' + v % 10; v /= 10; }
    UINT32 i = 0;
    while (tlen-- > 0 && i < cap - 1) out[i++] = tmp[tlen];
    if (i < cap - 1) out[i++] = ' ';
    while (*unit && i < cap - 1) out[i++] = *unit++;
    out[i] = 0;
}

/* 진행률 모달과 같은 chrome (40×8 박스 + 그림자 + frame + 타이틀 + 하단
 * "Press Esc to Cancel" 힌트) 을 그리는 공통 함수.  caller 는 box_x / box_y
 * 를 받아 본문 (row 3..4) 만 자기 컨텐트로 채움. */
static void draw_modal_chrome(surface_t *s, const char *title,
                              UINT32 *out_box_x, UINT32 *out_box_y)
{
    UINT32 box_x = (UI_COLS - PROGRESS_BOX_W) / 2;
    UINT32 box_y = (UI_ROWS - PROGRESS_BOX_H) / 2;

    /* 그림자 (오른쪽·아래 1 cell, dark gray). */
    ui_fill_rect(s,
                 (box_x + 1) * UI_CELL_W,
                 (box_y + PROGRESS_BOX_H) * UI_CELL_H,
                 PROGRESS_BOX_W * UI_CELL_W,
                 UI_CELL_H,
                 CGA_DARK_GRAY);
    ui_fill_rect(s,
                 (box_x + PROGRESS_BOX_W) * UI_CELL_W,
                 (box_y + 1) * UI_CELL_H,
                 UI_CELL_W,
                 (PROGRESS_BOX_H) * UI_CELL_H,
                 CGA_DARK_GRAY);

    /* 본체 — body 팔레트 (깊은 파랑 + 흰 frame). */
    ui_fill_rect(s,
                 box_x * UI_CELL_W,
                 box_y * UI_CELL_H,
                 PROGRESS_BOX_W * UI_CELL_W,
                 PROGRESS_BOX_H * UI_CELL_H,
                 UI_PAL_BODY_BG);
    UINT32 px_l = box_x * UI_CELL_W;
    UINT32 px_r = (box_x + PROGRESS_BOX_W - 1) * UI_CELL_W;
    UINT32 py_t = box_y * UI_CELL_H;
    UINT32 py_b = (box_y + PROGRESS_BOX_H - 1) * UI_CELL_H;
    ui_draw_char(s, px_l, py_t, 0xC9, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    ui_draw_char(s, px_r, py_t, 0xBB, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    ui_draw_char(s, px_l, py_b, 0xC8, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    ui_draw_char(s, px_r, py_b, 0xBC, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    for (UINT32 c = 1; c < PROGRESS_BOX_W - 1; c++) {
        ui_draw_char(s, (box_x + c) * UI_CELL_W, py_t, 0xCD, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
        ui_draw_char(s, (box_x + c) * UI_CELL_W, py_b, 0xCD, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    }
    for (UINT32 r = 1; r < PROGRESS_BOX_H - 1; r++) {
        ui_draw_char(s, px_l, (box_y + r) * UI_CELL_H, 0xBA, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
        ui_draw_char(s, px_r, (box_y + r) * UI_CELL_H, 0xBA, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    }

    /* 타이틀 */
    UINT32 tlen = ui_strwidth_cells(title);
    UINT32 tx   = box_x + (PROGRESS_BOX_W - tlen) / 2;
    ui_draw_string(s, tx, box_y + 1, title, UI_PAL_BODY_ACCENT, UI_PAL_BODY_BG);

    /* 하단 "Press Esc to Cancel" 힌트 (Cancelling… 은 캘러가 별도 처리). */
    const char *hint = "Press Esc to Cancel";
    UINT32 hlen = ui_strwidth_cells(hint);
    UINT32 hx   = box_x + (PROGRESS_BOX_W - hlen) / 2;
    ui_draw_string(s, hx, box_y + PROGRESS_BOX_H - 2,
                   hint, UI_PAL_BODY_DIM, UI_PAL_BODY_BG);

    if (out_box_x) *out_box_x = box_x;
    if (out_box_y) *out_box_y = box_y;
}

/* Naming 단계 (Save 전 / Rename) — 진행률 모달과 같은 chrome, 본문 영역만
 * "Slot Name:" 라벨 + LIGHT_GRAY 입력 필드.  Save 흐름은 Enter 후 progress
 * 모달로 자연스럽게 전환 (같은 box 자리, 본문만 갈아끼움). */
static void draw_naming_modal(surface_t *s)
{
    const char *title = ss_state.naming_for_save
                        ? "Saving Snapshot"     /* progress 와 동일 — 매끄러운 전환 */
                        : "Rename Snapshot";

    UINT32 box_x, box_y;
    draw_modal_chrome(s, title, &box_x, &box_y);

    /* 본문 row 3: "Snapshot Name:" 라벨 가운데 정렬. */
    const char *label = "Snapshot Name:";
    UINT32 llen = ui_strwidth_cells(label);
    UINT32 lx   = box_x + (PROGRESS_BOX_W - llen) / 2;
    ui_draw_string(s, lx, box_y + 3, label, UI_PAL_BODY_TEXT, UI_PAL_BODY_BG);

    /* 본문 row 4: LIGHT_GRAY 입력 필드 띠 — 진행률 바와 같은 자리 (36 cells). */
    UINT32 field_w = PROGRESS_BOX_W - 4;
    UINT32 field_x = box_x + 2;
    UINT32 field_y = box_y + 4;
    ui_fill_rect(s, field_x * UI_CELL_W, field_y * UI_CELL_H,
                 field_w * UI_CELL_W, UI_CELL_H, CGA_LIGHT_GRAY);

    /* 텍스트 + block 커서 — 좌측 1 cell padding.  커서 위치 글자는 색
     * 반전 (BLACK bg, LIGHT_GRAY fg) 으로 터미널 풍 표시.  커서가 끝에
     * 있으면 빈 cell 에 반전 블록 추가. */
    UINT32 text_x   = field_x + 1;
    UINT32 text_cap = field_w - 2;
    UINT32 drawn = 0;
    for (UINT32 i = 0; i < ss_state.naming_len && drawn < text_cap; i++, drawn++) {
        BOOLEAN at_cursor = (i == ss_state.naming_cursor);
        UINT32 fg = at_cursor ? CGA_LIGHT_GRAY : CGA_BLACK;
        UINT32 bg = at_cursor ? CGA_BLACK      : CGA_LIGHT_GRAY;
        ui_draw_char(s, (text_x + drawn) * UI_CELL_W, field_y * UI_CELL_H,
                     (UINT8)ss_state.naming_buf[i], fg, bg);
    }
    /* 커서가 끝(naming_cursor == naming_len) 이면 빈 cell 에 표시. */
    if (ss_state.naming_cursor == ss_state.naming_len && drawn < text_cap) {
        ui_draw_char(s, (text_x + drawn) * UI_CELL_W, field_y * UI_CELL_H,
                     ' ', CGA_LIGHT_GRAY, CGA_BLACK);
    }
}

static void draw_progress_modal(surface_t *s)
{
    if (!ss_state.save_in_progress && !ss_state.load_in_progress) return;

    const char *title = ss_state.save_in_progress
                        ? "Saving Snapshot" : "Loading Snapshot";
    UINT32 box_x, box_y;
    draw_modal_chrome(s, title, &box_x, &box_y);

    /* 카운터 — "X MB / Y MB" */
    char counter[40];
    char cur_buf[16], total_buf[16];
    format_progress_size(ss_state.progress_bytes, cur_buf, sizeof(cur_buf));
    format_progress_size(ss_state.progress_total, total_buf, sizeof(total_buf));
    UINT32 ci = 0;
    for (UINT32 k = 0; cur_buf[k] && ci < sizeof(counter) - 1; k++)
        counter[ci++] = cur_buf[k];
    if (ci + 3 < sizeof(counter)) {
        counter[ci++] = ' '; counter[ci++] = '/'; counter[ci++] = ' ';
    }
    for (UINT32 k = 0; total_buf[k] && ci < sizeof(counter) - 1; k++)
        counter[ci++] = total_buf[k];
    counter[ci] = 0;
    UINT32 clen = ui_strwidth_cells(counter);
    UINT32 cx   = box_x + (PROGRESS_BOX_W - clen) / 2;
    ui_draw_string(s, cx, box_y + 3, counter, UI_PAL_BODY_TEXT, UI_PAL_BODY_BG);

    /* 진행바 — 36 cells 폭, baseline = progress_total. */
    UINT32 bar_w   = PROGRESS_BOX_W - 4;     /* 36 cells */
    UINT32 bar_x   = box_x + 2;
    UINT32 bar_y   = box_y + 4;
    UINT32 filled  = 0;
    if (ss_state.progress_total > 0) {
        UINT64 num   = ss_state.progress_bytes * bar_w;
        filled = (UINT32)(num / ss_state.progress_total);
        if (filled > bar_w) filled = bar_w;
    }
    for (UINT32 c = 0; c < bar_w; c++) {
        UINT8 ch = (c < filled) ? 0xDB : 0xB0;   /* full / shade light */
        ui_draw_char(s, (bar_x + c) * UI_CELL_W, bar_y * UI_CELL_H,
                     ch, CGA_LIGHT_CYAN, UI_PAL_BODY_BG);
    }

    /* Cancel 요청 시 chrome 의 "Press Esc to Cancel" 위에 "Cancelling..."
     * 으로 덮어쓰기.  먼저 hint 행 인터널을 BODY_BG 로 지워서 짧은 문구로
     * 바뀔 때 이전 글자 잔존 방지. */
    if (ss_state.cancel_requested) {
        UINT32 hint_y = box_y + PROGRESS_BOX_H - 2;
        ui_fill_rect(s, (box_x + 1) * UI_CELL_W, hint_y * UI_CELL_H,
                     (PROGRESS_BOX_W - 2) * UI_CELL_W, UI_CELL_H,
                     UI_PAL_BODY_BG);
        const char *msg = "Cancelling...";
        UINT32 mlen = ui_strwidth_cells(msg);
        UINT32 mx   = box_x + (PROGRESS_BOX_W - mlen) / 2;
        ui_draw_string(s, mx, hint_y, msg, UI_PAL_BODY_DIM, UI_PAL_BODY_BG);
    }
}

/* ================================================================== */
/* Progress callback — snapshot.c 의 save / load 가 매 chunk 호출        */
/* ================================================================== */

static BOOLEAN snap_progress_cb(UINT64 bytes_written, void *arg)
{
    (void)arg;
    ss_state.progress_bytes = bytes_written;

    /* Esc 검사 — input event drain.  Esc 가 보이면 cancel flag set,
     * snapshot.c 가 다음 callback 검사 시 EFI_ABORTED return.  Quick path
     * 도 같은 입력 채널에서 Esc 만 가로챔 — 다른 키는 무시 (게스트로도
     * 안 흘림). */
    ui_event_t ev;
    while (input_router_poll_ui_event(&ev)) {
        if (ev.type == UI_EVENT_KEY && ev.key.down &&
            !KBD_KEY_IS_E0(ev.key.key) &&
            (UINT8)(ev.key.key & 0xFF) == 0x01 /* Esc */) {
            ss_state.cancel_requested = TRUE;
        }
    }

    /* 화면 갱신.
     *   풀스크린 path : render() 가 hypervisor_surface 의 모든 요소 redraw
     *                   (menubar / 박스 / list / detail / progress modal).
     *   Quick path    : modal 만 그리고 used 를 modal rect 로 좁힘.
     *                   compositor 의 LAYER_OVERLAY ANCHOR_CENTER 가 게스트
     *                   화면 중앙에 modal 만 합성한다. */
    if (ss_state.quick_progress_active) {
        draw_progress_modal(&hypervisor_surface);
        UINT32 box_x = (UI_COLS - PROGRESS_BOX_W) / 2;
        UINT32 box_y = (UI_ROWS - PROGRESS_BOX_H) / 2;
        /* shadow 1 cell 까지 used 에 포함. */
        hypervisor_surface.used.x = box_x * UI_CELL_W;
        hypervisor_surface.used.y = box_y * UI_CELL_H;
        hypervisor_surface.used.w = (PROGRESS_BOX_W + 1) * UI_CELL_W;
        hypervisor_surface.used.h = (PROGRESS_BOX_H + 1) * UI_CELL_H;
        hypervisor_surface.dirty  = hypervisor_surface.used;
    } else {
        ss_state.dirty = TRUE;
        render();
        ss_state.dirty = FALSE;
    }
    /* §snap-progress — both paths run in ui_tick on the present thread, which holds `presenting`
     * (the Quick hotkeys are only posted from the input thread — ui_snapshot_quick_tick): present
     * here, lock-free.  The snapshot engine calls this from the waiting thread, never the vCPU. */
    present_force_in_callback();

    /* cancel 요청 시 FALSE 반환 → snapshot 가 EFI_ABORTED. */
    return !ss_state.cancel_requested;
}

/* "Couldn't save - %d MB free" message format helper. */
static void format_enospc_msg(char *out, UINT32 cap, UINT64 free_bytes)
{
    UINT32 free_mb = (UINT32)(free_bytes / (1024ULL * 1024ULL));
    char num[12];
    UINT32 nlen = 0;
    if (free_mb == 0) num[nlen++] = '0';
    while (free_mb && nlen < sizeof(num)) {
        num[nlen++] = '0' + free_mb % 10;
        free_mb /= 10;
    }
    UINT32 i = 0;
    const char *prefix = "Disk full - ";
    while (prefix[i] && i < cap - 1) { out[i] = prefix[i]; i++; }
    while (nlen-- > 0 && i < cap - 1) out[i++] = num[nlen];
    const char *suffix = " MB free";
    for (UINT32 k = 0; suffix[k] && i < cap - 1; k++) out[i++] = suffix[k];
    out[i] = 0;
}

/* 실 Save 작업.
 *   Pre-flight: meta partition free space < 1 MB 면 즉시 fatal modal.
 *   Save: pending_meta + pending_thumb 채우고 snapshot_save.
 *   ENOSPC / 다른 실패: snapshot_save 의 fail 분기가 partial file 자동
 *     삭제, 여기선 fatal modal 로 사용자 알림.
 *   설계 동결: design doc §Save 흐름 — Progress + Rollback 의 Progress
 *     박스 (자유공간 진행바 + Cancel) 는 snapshot_save 비동기화가 선행
 *     되어야 하므로 후속 작업.  현재는 동기 5초 + "Saving snapshot..."
 *     pre-toast + Saved/Failed post-toast.  엔진의 progress callback API
 *     (snapshot_set_progress_cb) 는 wire 됨, UI 가 비동기 진입 후 사용.    */
static void do_save_to(UINT8 engine_slot, const char *label)
{
    /* Stage thumb 먼저 — estimate 가 thumb 사이즈를 포함해 baseline 잡도록. */
    vga_mode_info_t mode;
    vga_describe_mode(&mode);
    snapshot_set_pending_meta(label, mode.kind, mode.bpp, mode.w, mode.h);
    build_pending_thumb();
    if (thumb_pending_w && thumb_pending_h) {
        snapshot_set_pending_thumb(thumb_pending_buf,
                                   thumb_pending_w, thumb_pending_h);
    }

    /* Pre-flight: 실제 디스크에 쓸 byte 합 (RLE 통과 후) 을 미리 계산해
     * 진행률 baseline 으로 쓰고, free 가 그보다 작으면 ENOSPC. */
    UINT64 free_at_start  = meta_free_bytes();
    UINT64 estimated_size = snapshot_estimate_save_bytes();
    if (free_at_start < estimated_size) {
        char msg[64];
        format_enospc_msg(msg, sizeof(msg), free_at_start);
        ui_modal_info("Snapshot", msg);
        return;
    }

    /* Progress modal state 진입.  callback 이 매 chunk 갱신. */
    ss_state.save_in_progress = TRUE;
    ss_state.cancel_requested = FALSE;
    ss_state.progress_bytes   = 0;
    ss_state.progress_total   = estimated_size;
    snapshot_set_progress_cb(snap_progress_cb, NULL);
    EFI_STATUS st = snapshot_save_on_vcpu(engine_slot);

    /* Progress modal 종료. */
    ss_state.save_in_progress = FALSE;
    snapshot_set_progress_cb(NULL, NULL);

    if (EFI_ERROR(st)) {
        serial_printf("[ui-snapshot] save slot %d failed: 0x%lx\n",
                      (INT64)engine_slot, (UINT64)st);
        if (st == EFI_VOLUME_FULL || st == EFI_OUT_OF_RESOURCES) {
            char msg[64];
            format_enospc_msg(msg, sizeof(msg), meta_free_bytes());
            ui_modal_info("Snapshot", msg);
        } else if (st == EFI_ABORTED) {
            ui_toast_show("Save cancelled");
        } else {
            ui_toast_show("Save failed");
        }
    } else {
        ui_toast_show("Snapshot saved");
    }

    /* Save 후 selected slot 메타만 재충전.  Overwrite 경로에서만 의미 —
     * Add 경로는 commit 헬퍼가 save 성공 시점에 직접 insert+refill 함.
     * `+` 행에선 (Add 경로 진행 중) 스킵. */
    invalidate_thumb_cache();
    if (!ss_is_plus_row(ss_state.selected)) {
        UINT32 a = ss_row_to_array(ss_state.selected);
        if (a < ss_slot_count) {
            ss_slot_t *s = &ss_slots[a];
            if (s->engine_slot == engine_slot) {
                s->filled = TRUE;
                fill_slot_meta(s, engine_slot);
            }
        }
    }
    clamp_scroll();
    ss_state.dirty = TRUE;
}

/* ================================================================== */
/* In-memory 슬롯 mutation (Add / Clear / Remove)                       */
/* ================================================================== */

/* Move Up/Down — 인접 행과 visible swap.  slot↔slot 은 array 두 entry swap,
 * `+` 가 끼면 ss_plus_pos 만 이동 (array 변경 없음).  selected 가 swap 대상
 * 을 따라가도록 갱신. */
static void ss_swap_with(UINT32 a, UINT32 b)
{
    if (a == b) return;
    BOOLEAN a_plus = (a == ss_plus_pos);
    BOOLEAN b_plus = (b == ss_plus_pos);
    if (a_plus) {
        ss_plus_pos = b;
    } else if (b_plus) {
        ss_plus_pos = a;
    } else {
        UINT32 ai = ss_row_to_array(a);
        UINT32 bi = ss_row_to_array(b);
        ss_slot_t tmp = ss_slots[ai];
        ss_slots[ai] = ss_slots[bi];
        ss_slots[bi] = tmp;
    }
}

static void on_move_up(void)
{
    UINT32 s = ss_state.selected;
    if (s == 0) return;
    ss_swap_with(s, s - 1);
    ss_state.selected = s - 1;
    invalidate_thumb_cache();
    clamp_scroll();
    ss_state.dirty = TRUE;
    order_idx_write();
}

static void on_move_down(void)
{
    UINT32 s = ss_state.selected;
    if (s + 1 >= ss_total_slots()) return;
    ss_swap_with(s, s + 1);
    ss_state.selected = s + 1;
    invalidate_thumb_cache();
    clamp_scroll();
    ss_state.dirty = TRUE;
    order_idx_write();
}

/* selected slot 자체 제거.  engine_delete 후 in-memory shift.
 * plus_pos 도 필요시 조정 (`+` 가 제거된 슬롯보다 visible 아래에 있었으면
 * 한 칸 위로). */
static void do_remove_snapshot(void)
{
    if (ss_slot_count == 0) return;
    if (ss_is_plus_row(ss_state.selected)) return;
    UINT32 visible_idx = ss_state.selected;
    UINT32 array_idx   = ss_row_to_array(visible_idx);
    ss_slot_t *s = &ss_slots[array_idx];
    EFI_STATUS st = snapshot_delete(s->engine_slot);
    if (EFI_ERROR(st)) {
        ui_toast_show("Delete failed");
        serial_printf("[ui-snapshot] delete slot %d failed: 0x%lx\n",
                      (INT64)s->engine_slot, (UINT64)st);
        return;
    }
    /* Array shift down. */
    for (UINT32 i = array_idx; i + 1 < ss_slot_count; i++) {
        ss_slots[i] = ss_slots[i + 1];
    }
    ss_slot_count--;
    /* `+` visible 위치 조정: 제거된 슬롯이 visible 상 `+` 보다 위였으면
     * `+` 도 한 칸 위로 이동 (visible 좌표계 유지). */
    if (visible_idx < ss_plus_pos) ss_plus_pos--;
    /* selected clamp. */
    UINT32 total = ss_total_slots();
    if (ss_state.selected >= total) ss_state.selected = total - 1;
    invalidate_thumb_cache();
    clamp_scroll();
    ui_toast_show("Snapshot deleted");
    ss_state.dirty = TRUE;
    order_idx_write();
}

/* S 키 / Save Here 버튼 — 채워진 스냅샷 덮어쓰기 (라벨 유지).  슬롯 0 개
 * 상태에선 noop (A 키로 첫 스냅샷 추가해야 함). */
static void on_save_here(void)
{
    if (ss_is_plus_row(ss_state.selected)) return;
    const ss_slot_t *slot = ss_slot_at(ss_state.selected);

    ss_state.pending_op          = SS_PENDING_OVERWRITE;
    ss_state.pending_engine_slot = slot->engine_slot;
    str_copy(ss_state.pending_label,
             sizeof(ss_state.pending_label), slot->label);
    char prompt[80];
    str_copy(prompt, sizeof(prompt), "Overwrite ");
    UINT32 i = 10;
    for (UINT32 k = 0; slot->label[k] && i < sizeof(prompt) - 2; k++)
        prompt[i++] = slot->label[k];
    prompt[i++] = '?';
    prompt[i] = 0;
    ui_modal_confirm("Snapshot", prompt);
}

/* `[+]` 행에서 Enter 시 호출 — 새 스냅샷 추가.  항상 리스트 끝에 append.
 * 이름 입력 모달 진입 → Enter commit 시 engine_slot 할당 + 리스트 삽입 +
 * do_save_to.  Esc 취소 시 아무것도 안 만듦. */
static void on_add_snapshot(void)
{
    if (ss_slot_count >= SS_MAX_USER_SLOTS) {
        ui_toast_show("Snapshot limit reached");
        return;
    }
    /* 즉시 reserve 안 함 — commit 시점에 alloc + insert.  naming_engine_slot
     * = 0xFF 가 "add new" 마커.  target 은 Add 흐름에선 미사용 (insert 위치
     * 는 commit 시점의 ss_plus_pos). */
    ss_state.naming_active       = TRUE;
    ss_state.naming_for_save     = TRUE;
    ss_state.naming_target_slot  = ss_plus_pos;
    ss_state.naming_engine_slot  = 0xFF;
    ss_state.naming_buf[0] = 0;
    ss_state.naming_len    = 0;
    ss_state.naming_cursor = 0;
    ss_state.dirty = TRUE;
}

/* Confirm 모달 통과 후 실제 Load 실행.  on_load() 와 consume_pending_op()
 * 의 LOAD 분기에서 둘 다 호출 가능하지만 현재는 후자만 통과 (모달 의무). */
static void do_load_engine_slot(UINT8 engine_slot)
{
    /* Progress modal state 진입.  total 은 file size — peek 으로 즉시 읽음. */
    snapshot_metadata_t md;
    UINT64 total = 0;
    if (snapshot_peek_metadata(engine_slot, &md) == EFI_SUCCESS)
        total = md.file_size;
    ss_state.load_in_progress = TRUE;
    ss_state.cancel_requested = FALSE;
    ss_state.progress_bytes   = 0;
    ss_state.progress_total   = total;
    snapshot_set_progress_cb(snap_progress_cb, NULL);

    EFI_STATUS st = snapshot_load_on_vcpu(engine_slot);

    ss_state.load_in_progress = FALSE;
    snapshot_set_progress_cb(NULL, NULL);

    if (EFI_ERROR(st)) {
        if (st == EFI_ABORTED) {
            /* §load-cancel — Esc stops only the read-into-memory phase: nothing changed. */
            ui_toast_show("Load cancelled");
        } else if (st == EFI_SECURITY_VIOLATION) {
            ui_toast_show("Not loaded - a disk changed since this snapshot");
        } else {
            ui_toast_show("Load failed");
        }
        serial_printf("[ui-snapshot] load slot %d failed: 0x%lx\n",
                      (INT64)engine_slot, (UINT64)st);
        after_action_re_enumerate();
        return;
    }
    /* Load 성공 — Layer 1 거치지 않고 게스트로 직행 (이미 vmrun resume
     * 상태로 복원됨). */
    ss_state.exit_request = UI_SNAPSHOT_EXIT_RUNNING;
}

/* §pool-gen — a reason paragraph as an info modal (left aligned, wrapped). */
static void guard_info(const char *why)
{
    static char buf[10][52];                       /* ≤ 6 wrapped + blank + 3 fixed */
    const char *lines[10];
    UINT32 n = 0;
    while (*why && n < 6) {
        while (*why == ' ') why++;
        UINT32 len = 0, cut = 0;
        while (why[len] && len < 48) { if (why[len] == ' ') cut = len; len++; }
        if (why[len] && cut) len = cut;
        for (UINT32 i = 0; i < len; i++) buf[n][i] = why[i];
        buf[n][len] = 0;
        lines[n] = buf[n];
        n++;
        why += len;
    }
    buf[n][0] = 0; lines[n] = buf[n]; n++;
    str_copy(buf[n], sizeof buf[n], "Restoring puts the old guest memory over the");
    lines[n] = buf[n]; n++;
    str_copy(buf[n], sizeof buf[n], "newer disk - its file system can be damaged.");
    lines[n] = buf[n]; n++;
    str_copy(buf[n], sizeof buf[n], "OK = choose whether to restore it anyway.");
    lines[n] = buf[n]; n++;
    ui_modal_info_lines("Disk Changed Since This Snapshot", lines, n, UI_MODAL_LINES_LEFT);
}

/* Load 진입점 — destructive 동작이라 confirm modal 의무.
 * Yes 통과 → consume_pending_op 에서 do_load_engine_slot 호출. */
static void on_load(void)
{
    if (ss_is_plus_row(ss_state.selected)) return;
    const ss_slot_t *slot = ss_slot_at(ss_state.selected);
    if (!slot->filled) return;
    if (slot->stale) {
        ui_toast_show("Snapshot HW config mismatch - Load disabled");
        return;
    }

    ss_state.pending_op          = SS_PENDING_LOAD;
    ss_state.pending_engine_slot = slot->engine_slot;
    str_copy(ss_state.pending_label,
             sizeof(ss_state.pending_label), slot->label);

    /* §pool-gen — another machine / program wrote a disk after this save: say who,
     * then offer the forced restore (DESIGN-INSTALL-LAYOUT.md §스냅샷 가드). */
    {
        static char why[320];
        if (snapshot_disk_guard_slot(slot->engine_slot, why, sizeof why)) {
            ss_state.pending_op = SS_PENDING_GUARD_INFO;
            guard_info(why);
            return;
        }
    }

    /* prompt: "Load <label>? Current state will be lost."  body 가 modal
     * 한 줄 cap (MODAL_BODY_MAX=120) 안에 들어가도록 label 만 짧게 인용. */
    char prompt[100];
    UINT32 i = 0;
    const char *prefix = "Load ";
    while (prefix[i] && i < sizeof(prompt) - 1) { prompt[i] = prefix[i]; i++; }
    for (UINT32 k = 0; slot->label[k] && i < sizeof(prompt) - 1; k++)
        prompt[i++] = slot->label[k];
    const char *suffix = "? Current state will be lost.";
    for (UINT32 k = 0; suffix[k] && i < sizeof(prompt) - 1; k++)
        prompt[i++] = suffix[k];
    prompt[i] = 0;
    ui_modal_confirm("Snapshot", prompt);
}

static void on_enter(void)
{
    /* `+` 행 위 Enter = Add Snapshot (naming → save → append). */
    if (ss_is_plus_row(ss_state.selected)) {
        on_add_snapshot();
        return;
    }
    const ss_slot_t *slot = ss_slot_at(ss_state.selected);

    /* Focus 가 버튼이면 그 버튼 활성. */
    if (ss_state.focus == SS_FOCUS_BUTTON) {
        if (ss_state.button_focus == SS_BTN_LOAD && slot->filled) on_load();
        else                                                       on_save_here();
        return;
    }

    /* Focus = LIST: default 액션 = Load (slot 은 항상 filled, `+` 는 위에서 처리). */
    if (slot->filled) on_load();
}

/* R 키 / 메뉴 Rename — naming 단계 진입 (FOR_SAVE=FALSE 라 commit 후 닫힘). */
static void on_rename(void)
{
    if (ss_is_plus_row(ss_state.selected)) return;
    const ss_slot_t *slot = ss_slot_at(ss_state.selected);
    ss_state.naming_active       = TRUE;
    ss_state.naming_for_save     = FALSE;
    ss_state.naming_target_slot  = ss_state.selected;
    ss_state.naming_engine_slot  = slot->engine_slot;
    str_copy(ss_state.naming_buf, sizeof(ss_state.naming_buf),
             snapshot_slot_name(slot->engine_slot));
    ss_state.naming_len = 0;
    while (ss_state.naming_buf[ss_state.naming_len]) ss_state.naming_len++;
    ss_state.naming_cursor = ss_state.naming_len;   /* 기존 이름 끝에 커서 */
    ss_state.dirty = TRUE;
}

/* Naming 모드 키 — 진행률 모달과 같은 chrome 위에서 타이핑.  Enter commit,
 * Esc cancel, Backspace 삭제, 그 외는 ASCII 누적 (32 바이트 cap). */
static char naming_scancode_to_ascii(UINT16 key);   /* forward */
static void do_commit_naming(void)
{
    UINT32 target = ss_state.naming_target_slot;
    BOOLEAN was_save = ss_state.naming_for_save;
    UINT8   esl     = ss_state.naming_engine_slot;
    char    name[40];
    str_copy(name, sizeof(name), ss_state.naming_buf);

    /* §snap-name — the name becomes the file name: refuse what a file cannot be called (or a
     * name already taken) and keep the box open for a fix.  Save Here keeps its name. */
    if (!was_save || esl == 0xFF) {
        const char *why = snapshot_name_problem(name, was_save ? 0xFF : esl);
        if (why) { ui_toast_show(why); ss_state.dirty = TRUE; return; }
    }

    ss_state.naming_active = FALSE;
    ss_state.naming_len    = 0;
    ss_state.naming_cursor = 0;
    ss_state.naming_buf[0] = 0;

    if (was_save) {
        BOOLEAN is_add = (esl == 0xFF);

        if (is_add) {
            /* Add Snapshot 흐름 — engine_slot 할당하되 리스트엔 아직 삽입
             * 안 함.  Save 도중 (empty) 중간상태가 슬롯 리스트에 노출되지
             * 않게 deferred insertion.  성공 후에만 in-memory slot 생성. */
            esl = snapshot_bind_new(name);
            if (esl == 0xFF) {
                ui_toast_show("Snapshot limit reached");
                return;
            }
        }

        do_save_to(esl, name);

        if (is_add) {
            /* Save 성공 판단 = engine 에 슬롯 valid.  성공이면 `+` 위치
             * 에 append (visible 측 새 슬롯 = 이전 `+` 자리, `+` 가
             * 우측으로 한 칸 이동).  실패면 in-memory 변경 없음. */
            if (!snapshot_slot_valid(esl)) snapshot_unbind(esl);   /* failed · cancelled */
            else {
                UINT32 array_idx = ss_plus_pos;   /* visible plus → array 경계 */
                if (array_idx > ss_slot_count) array_idx = ss_slot_count;
                for (UINT32 i = ss_slot_count; i > array_idx; i--) {
                    ss_slots[i] = ss_slots[i - 1];
                }
                ss_slot_t *s = &ss_slots[array_idx];
                s->engine_slot   = esl;
                s->filled        = TRUE;
                s->stale         = FALSE;
                s->label[0]      = 0;
                s->size_str[0]   = 0;
                s->saved_str[0]  = 0;
                s->ram_str[0]    = 0;
                s->mode_str[0]   = 0;
                fill_slot_meta(s, esl);
                ss_slot_count++;
                ss_state.selected = array_idx;     /* 새 슬롯 visible 위치 */
                ss_plus_pos = ss_slot_count;        /* `+` 항상 끝으로 복귀 */
                clamp_scroll();
                ss_state.dirty = TRUE;
                order_idx_write();
            }
        }
    } else {
        /* Rename 흐름 — in-memory label + payload 헤더.  target 은
         * visible 위치, ss_row_to_array 로 array idx 변환. */
        if (target < ss_total_slots() && !ss_is_plus_row(target)) {
            UINT32 a = ss_row_to_array(target);
            if (a < ss_slot_count) {
                ss_slot_t *s = &ss_slots[a];
                if (s->filled) {
                    EFI_STATUS st = snapshot_rename(s->engine_slot, name);
                    if (EFI_ERROR(st)) ui_toast_show("Rename failed");
                    else {
                        ui_toast_show("Renamed");
                        fill_slot_meta(s, s->engine_slot);   /* keeps a [bad] mark */
                        order_idx_write();                   /* the order file names it */
                    }
                }
            }
        }
        invalidate_thumb_cache();
        ss_state.dirty = TRUE;
    }
}

static void naming_handle_key(UINT16 key)
{
    /* E0 prefix — 화살표 / Home / End / Forward Delete 로 커서 조작. */
    if (KBD_KEY_IS_E0(key)) {
        UINT8 e0sc = (UINT8)(key & 0xFF);
        switch (e0sc) {
        case 0x4B:   /* ← */
            if (ss_state.naming_cursor > 0) {
                ss_state.naming_cursor--;
                ss_state.dirty = TRUE;
            }
            return;
        case 0x4D:   /* → */
            if (ss_state.naming_cursor < ss_state.naming_len) {
                ss_state.naming_cursor++;
                ss_state.dirty = TRUE;
            }
            return;
        case 0x47:   /* Home */
            if (ss_state.naming_cursor != 0) {
                ss_state.naming_cursor = 0;
                ss_state.dirty = TRUE;
            }
            return;
        case 0x4F:   /* End */
            if (ss_state.naming_cursor != ss_state.naming_len) {
                ss_state.naming_cursor = ss_state.naming_len;
                ss_state.dirty = TRUE;
            }
            return;
        case 0x53:   /* Forward Delete (cursor 위치 글자 삭제) */
            if (ss_state.naming_cursor < ss_state.naming_len) {
                for (UINT32 i = ss_state.naming_cursor;
                     i + 1 < ss_state.naming_len; i++) {
                    ss_state.naming_buf[i] = ss_state.naming_buf[i + 1];
                }
                ss_state.naming_len--;
                ss_state.naming_buf[ss_state.naming_len] = 0;
                ss_state.dirty = TRUE;
            }
            return;
        default:
            return;
        }
    }

    UINT8 sc = (UINT8)(key & 0xFF);

    if (sc == 0x01) {           /* Esc — cancel naming, 닫힘 */
        ss_state.naming_active = FALSE;
        ss_state.naming_len    = 0;
        ss_state.naming_cursor = 0;
        ss_state.naming_buf[0] = 0;
        ss_state.dirty = TRUE;
        return;
    }
    if (sc == 0x1C) {           /* Enter — commit */
        do_commit_naming();
        return;
    }
    if (sc == 0x0E) {           /* Backspace — cursor 좌측 글자 삭제 */
        if (ss_state.naming_cursor > 0) {
            for (UINT32 i = ss_state.naming_cursor - 1;
                 i + 1 < ss_state.naming_len; i++) {
                ss_state.naming_buf[i] = ss_state.naming_buf[i + 1];
            }
            ss_state.naming_len--;
            ss_state.naming_cursor--;
            ss_state.naming_buf[ss_state.naming_len] = 0;
            ss_state.dirty = TRUE;
        }
        return;
    }
    char ch = naming_scancode_to_ascii(key);
    if (!ch) return;
    if (ss_state.naming_len >= 28) return;
    if (ss_state.naming_len >= sizeof(ss_state.naming_buf) - 1) return;
    /* cursor 위치에 삽입 — cursor 우측 글자들 1칸 right shift. */
    for (UINT32 i = ss_state.naming_len; i > ss_state.naming_cursor; i--) {
        ss_state.naming_buf[i] = ss_state.naming_buf[i - 1];
    }
    ss_state.naming_buf[ss_state.naming_cursor] = ch;
    ss_state.naming_len++;
    ss_state.naming_cursor++;
    ss_state.naming_buf[ss_state.naming_len] = 0;
    ss_state.dirty = TRUE;
}

/* PS/2 Set 1 scancode → ASCII (shift 적용).  미지원 키 = 0.
 * 영문 + 숫자 + 일반 punctuation 지원 (US layout 기준). */
static char naming_scancode_to_ascii(UINT16 key)
{
    if (KBD_KEY_IS_E0(key) || key == KBD_KEY_PAUSE) return 0;
    UINT8 sc = (UINT8)(key & 0xFF);
    BOOLEAN shift = kbd_dev_is_pressed(0x2A) || kbd_dev_is_pressed(0x36);

    /* 숫자 행 (0x02..0x0B): 1234567890 / !@#$%^&*() */
    static const char digits_lo[] = "1234567890";
    static const char digits_up[] = "!@#$%^&*()";
    if (sc >= 0x02 && sc <= 0x0B)
        return shift ? digits_up[sc - 0x02] : digits_lo[sc - 0x02];

    /* -=  /  _+  */
    if (sc == 0x0C) return shift ? '_' : '-';
    if (sc == 0x0D) return shift ? '+' : '=';

    /* QWERTY 행 (0x10..0x19): qwertyuiop / QWERTYUIOP */
    static const char row1_lo[] = "qwertyuiop";
    static const char row1_up[] = "QWERTYUIOP";
    if (sc >= 0x10 && sc <= 0x19)
        return shift ? row1_up[sc - 0x10] : row1_lo[sc - 0x10];

    /* [] / {} */
    if (sc == 0x1A) return shift ? '{' : '[';
    if (sc == 0x1B) return shift ? '}' : ']';

    /* ASDF 행 (0x1E..0x26): asdfghjkl / ASDFGHJKL */
    static const char row2_lo[] = "asdfghjkl";
    static const char row2_up[] = "ASDFGHJKL";
    if (sc >= 0x1E && sc <= 0x26)
        return shift ? row2_up[sc - 0x1E] : row2_lo[sc - 0x1E];

    /* ;'`\ / :"~| */
    if (sc == 0x27) return shift ? ':' : ';';
    if (sc == 0x28) return shift ? '"' : '\'';
    if (sc == 0x29) return shift ? '~' : '`';
    if (sc == 0x2B) return shift ? '|' : '\\';

    /* ZXCV 행 (0x2C..0x32): zxcvbnm / ZXCVBNM */
    static const char row3_lo[] = "zxcvbnm";
    static const char row3_up[] = "ZXCVBNM";
    if (sc >= 0x2C && sc <= 0x32)
        return shift ? row3_up[sc - 0x2C] : row3_lo[sc - 0x2C];

    /* ,./ / <>? */
    if (sc == 0x33) return shift ? '<' : ',';
    if (sc == 0x34) return shift ? '>' : '.';
    if (sc == 0x35) return shift ? '?' : '/';

    if (sc == 0x39) return ' ';
    return 0;
}

/* F1 — General Help.  Setup F1 / Layer 3 텍스트 앱 3종 F1 과 같은 컨셉-중심
 * 톤: [+] 행 = 추가 진입로, Quick 슬롯이 일반 리스트와 분리된 별도 슬롯
 * 이라는 사실에 집중.  키 목록은 보텀바와 Manage 드롭다운 shortcut 표시가
 * 책임. */
static void show_help(void)
{
    static const char *const help_lines[] = {
        "",
        "Snapshots save the running PC's exact state",
        "so you can return to it later.",
        "",
        "The list shows your snapshots.  Select a row",
        "and use the keys at the bottom of the screen,",
        "or the Manage menu, to load / save / rename /",
        "delete it.",
        "",
        "To add a snapshot, select the [+] row at the",
        "end of the list and press Enter.",
        "",
        "Quick Save / Quick Load live in a separate",
        "slot reached via hotkeys (Setup > Hotkey",
        "Bindings) or Manage > Quick.",
    };
    ui_modal_info_lines("General Help", help_lines,
                        sizeof(help_lines) / sizeof(help_lines[0]),
                        UI_MODAL_LINES_LEFT);
    ss_state.dirty = TRUE;
}

/* Del 키 / 메뉴 Delete — 단일 confirm modal "Delete <name>?".  슬롯 = 항상
 * 채워진 스냅샷이라 Clear/Remove 분리 불필요. */
static void on_delete(void)
{
    if (ss_is_plus_row(ss_state.selected)) return;
    const ss_slot_t *slot = ss_slot_at(ss_state.selected);

    ss_state.pending_op          = SS_PENDING_DELETE;
    ss_state.pending_engine_slot = slot->engine_slot;
    str_copy(ss_state.pending_label,
             sizeof(ss_state.pending_label), slot->label);
    char prompt[100];
    UINT32 i = 0;
    const char *prefix = "Delete ";
    while (prefix[i] && i < sizeof(prompt) - 1) { prompt[i] = prefix[i]; i++; }
    for (UINT32 k = 0; slot->label[k] && i < sizeof(prompt) - 1; k++)
        prompt[i++] = slot->label[k];
    if (i < sizeof(prompt) - 1) prompt[i++] = '?';
    prompt[i] = 0;
    ui_modal_confirm("Snapshot", prompt);
}

/* ================================================================== */
/* Manage 메뉴 dropdown                                                 */
/* ================================================================== */
/*
 * 좌상단 `M_anage` 메뉴바 항목 → dropdown → (optional) cascade.  마우스
 * 사용자가 Rename / Delete / Quick 작업에 접근하는 유일 경로.  키보드
 * 사용자는 글로벌 hotkey (S/L/R/Del/Enter) 또는 F10 → dropdown 진입.
 */

static BOOLEAN dd_gray_on_plus_row(void)
{
    return ss_is_plus_row(ss_state.selected);
}

/* Quick cascade 항목 활성 조건 — Quick slot (engine 0) 이 비어 있으면
 * Load / Clear 모두 회색.  Save 는 항상 활성. */
static BOOLEAN dd_gray_quick_load(void)  { return !snapshot_slot_valid(0); }
static BOOLEAN dd_gray_quick_clear(void) { return !snapshot_slot_valid(0); }

/* Action wrappers — on_* 핸들러 직접 호출. */
static void dd_act_save_here(void)   { on_save_here(); }
static void dd_act_load(void)        { on_load(); }
static void dd_act_rename(void)      { on_rename(); }
static void dd_act_delete(void)      { on_delete(); }
static void dd_act_add(void)         { on_add_snapshot(); }
static void dd_act_move_up(void)     { on_move_up(); }
static void dd_act_move_down(void)   { on_move_down(); }
/* Manage > Quick > Save/Load — Snapshot UI 안에서의 invocation 이므로
 * 외부 (RUNNING) 용 hotkey API (ui_snapshot_quick_save/load) 를 그대로
 * 부르면 안 됨.  그 API 는 quick_progress_active=TRUE 로 ui_layer 를
 * LAYER_OVERLAY 로 강제하는데, Snapshot UI 자체가 LAYER_HYPERVISOR_ONLY
 * 풀스크린이라 hypervisor_surface.used 가 modal rect 로만 좁혀져
 * postfx 가 그걸 풀스크린 확대로 띄움.  또한 tsc_pause_begin 이
 * 중복 호출 (Snapshot UI 진입 시 이미 paused) 됨.
 *
 * 대신 in-app 경로 (do_save_to / do_load_engine_slot) 를 slot 0 + label
 * "Quick" 으로 직접 호출.  진행 모달은 풀-render path 로 매 chunk 마다
 * Snapshot UI 전체를 다시 그림 — 깜빡임 없는 정상 동작. */
static void dd_act_quick_save(void)  { do_save_to(0, "Quick"); }
static void dd_act_quick_load(void)
{
    /* §pool-gen — the Quick slot is not in the slot list, so this is its only place
     * for the explanation and the forced restore (same path as on_load). */
    static char why[320];
    if (snapshot_disk_guard_slot(0, why, sizeof why)) {
        ss_state.pending_engine_slot = 0;
        str_copy(ss_state.pending_label, sizeof(ss_state.pending_label), "Quick");
        ss_state.pending_op = SS_PENDING_GUARD_INFO;
        guard_info(why);
        return;
    }
    do_load_engine_slot(0);
}
static void dd_act_quick_clear(void)
{
    EFI_STATUS st = snapshot_delete(0);
    if (EFI_ERROR(st)) {
        ui_toast_show("Quick clear failed");
        serial_printf("[ui-snapshot] quick_clear failed: 0x%lx\n", (UINT64)st);
    } else {
        ui_toast_show("Quick cleared");
    }
}

/* Move Up/Down gray 로직 — 첫 행에선 Up, 마지막 행에선 Down 불가. */
static BOOLEAN dd_gray_move_up(void)
{
    return ss_state.selected == 0;
}
static BOOLEAN dd_gray_move_down(void)
{
    return ss_state.selected + 1 >= ss_total_slots();
}

static const dd_item_t quick_items[] = {
    { DD_ACTION, "Save",  NULL, NULL,                dd_act_quick_save,  NULL },
    { DD_ACTION, "Load",  NULL, dd_gray_quick_load,  dd_act_quick_load,  NULL },
    { DD_ACTION, "Clear", NULL, dd_gray_quick_clear, dd_act_quick_clear, NULL },
};
static const dd_menu_t quick_menu = { quick_items, 3 };

static const dd_item_t manage_items[] = {
    { DD_ACTION,    "Save Here",    "S",       dd_gray_on_plus_row, dd_act_save_here, NULL },
    { DD_ACTION,    "Load",         "Enter",   dd_gray_on_plus_row, dd_act_load,      NULL },
    { DD_SEPARATOR, NULL,           NULL,      NULL,                NULL,             NULL },
    { DD_ACTION,    "Rename",       "R",       dd_gray_on_plus_row, dd_act_rename,    NULL },
    { DD_ACTION,    "Delete",       "Del",     dd_gray_on_plus_row, dd_act_delete,    NULL },
    { DD_SEPARATOR, NULL,           NULL,      NULL,                NULL,             NULL },
    { DD_ACTION,    "Move Up",      "Shift-\x18", dd_gray_move_up,   dd_act_move_up,   NULL },
    { DD_ACTION,    "Move Down",    "Shift-\x19", dd_gray_move_down, dd_act_move_down, NULL },
    { DD_SEPARATOR, NULL,           NULL,      NULL,                NULL,             NULL },
    { DD_ACTION,    "Add Snapshot", NULL,      NULL,                dd_act_add,       NULL },
    { DD_SEPARATOR, NULL,           NULL,      NULL,                NULL,             NULL },
    { DD_CASCADE,   "Quick",        NULL,      NULL,                NULL,             &quick_menu },
};
static const dd_menu_t manage_menu = { manage_items, 12 };

#define DD_MAIN_X  1   /* "M_anage" 라벨 시작 컬럼과 정렬 */
#define DD_MAIN_Y  1   /* menubar 바로 아래 */

static UINT32 dd_strlen(const char *s)
{
    UINT32 n = 0;
    if (s) while (s[n]) n++;
    return n;
}

/* 메뉴 박스 cell 폭 계산 — 가장 긴 label + (있으면) shortcut/cascade
 * marker.  inner = label + 2-gap + right.  outer = inner + 2-padding +
 * 2-border. */
static UINT32 dd_menu_width(const dd_menu_t *menu)
{
    UINT32 max_label = 0, max_right = 0;
    for (UINT8 i = 0; i < menu->n_items; i++) {
        const dd_item_t *it = &menu->items[i];
        if (it->kind == DD_SEPARATOR) continue;
        UINT32 ll = dd_strlen(it->label);
        if (ll > max_label) max_label = ll;
        UINT32 rl = 0;
        if (it->kind == DD_CASCADE)        rl = 1;        /* ► */
        else if (it->shortcut)              rl = dd_strlen(it->shortcut);
        if (rl > max_right) max_right = rl;
    }
    UINT32 inner = max_label;
    if (max_right > 0) inner += 2 + max_right;
    return inner + 4;   /* 좌우 padding 1 + 좌우 border 1 = 4 */
}

/* 첫 번째 선택 가능 항목 찾기 (separator / grayed 건너뜀). 0xFF 면 없음. */
static UINT8 dd_first_selectable(const dd_menu_t *menu)
{
    for (UINT8 i = 0; i < menu->n_items; i++) {
        const dd_item_t *it = &menu->items[i];
        if (it->kind == DD_SEPARATOR) continue;
        if (it->is_grayed && it->is_grayed()) continue;
        return i;
    }
    return 0xFF;
}

static void dd_open_manage(void)
{
    ss_state.dd_main = &manage_menu;
    ss_state.dd_state = DD_OPEN;
    UINT8 first = dd_first_selectable(&manage_menu);
    ss_state.dd_main_idx = (first == 0xFF) ? 0 : first;
    ss_state.dirty = TRUE;
}

static void dd_close(void)
{
    ss_state.dd_state = DD_CLOSED;
    ss_state.dirty = TRUE;
}

static BOOLEAN dd_is_open(void)
{
    return ss_state.dd_state != DD_CLOSED;
}

static void dd_move(const dd_menu_t *menu, UINT8 *idx, INT32 delta)
{
    INT32 n = menu->n_items;
    INT32 i = *idx;
    while (1) {
        i += delta;
        if (i < 0 || i >= n) return;   /* edge — no wrap */
        const dd_item_t *it = &menu->items[i];
        if (it->kind == DD_SEPARATOR) continue;
        if (it->is_grayed && it->is_grayed()) continue;
        *idx = (UINT8)i;
        ss_state.dirty = TRUE;
        return;
    }
}

static void dd_open_cascade_from_current(void)
{
    if (ss_state.dd_state != DD_OPEN) return;
    const dd_item_t *parent = &ss_state.dd_main->items[ss_state.dd_main_idx];
    if (parent->kind != DD_CASCADE || !parent->cascade) return;
    UINT8 first = dd_first_selectable(parent->cascade);
    ss_state.dd_cascade_idx = (first == 0xFF) ? 0 : first;
    ss_state.dd_state = DD_CASCADE_OPEN;
    ss_state.dirty = TRUE;
}

static void dd_activate_current(void)
{
    const dd_menu_t *menu;
    UINT8 idx;
    if (ss_state.dd_state == DD_CASCADE_OPEN) {
        menu = ss_state.dd_main->items[ss_state.dd_main_idx].cascade;
        idx = ss_state.dd_cascade_idx;
    } else {
        menu = ss_state.dd_main;
        idx = ss_state.dd_main_idx;
    }
    const dd_item_t *it = &menu->items[idx];
    if (it->kind == DD_CASCADE) {
        dd_open_cascade_from_current();
        return;
    }
    if (it->is_grayed && it->is_grayed()) return;
    dd_close();
    if (it->on_activate) it->on_activate();
}

static void dd_handle_key(UINT16 key)
{
    if (KBD_KEY_IS_E0(key)) {
        UINT8 sc = (UINT8)(key & 0xFF);
        if (ss_state.dd_state == DD_OPEN) {
            switch (sc) {
            case 0x48: dd_move(ss_state.dd_main, &ss_state.dd_main_idx, -1); return;
            case 0x50: dd_move(ss_state.dd_main, &ss_state.dd_main_idx, +1); return;
            case 0x4D: dd_open_cascade_from_current(); return;
            case 0x47:   /* Home */
                ss_state.dd_main_idx = 0;
                dd_move(ss_state.dd_main, &ss_state.dd_main_idx, 0);
                {
                    UINT8 f = dd_first_selectable(ss_state.dd_main);
                    if (f != 0xFF) { ss_state.dd_main_idx = f; ss_state.dirty = TRUE; }
                }
                return;
            case 0x4F: { /* End */
                /* 마지막에서 위로 첫 선택가능 찾기. */
                INT32 i = ss_state.dd_main->n_items - 1;
                while (i >= 0) {
                    const dd_item_t *it = &ss_state.dd_main->items[i];
                    if (it->kind != DD_SEPARATOR &&
                        !(it->is_grayed && it->is_grayed())) {
                        ss_state.dd_main_idx = (UINT8)i;
                        ss_state.dirty = TRUE;
                        return;
                    }
                    i--;
                }
                return;
            }
            default: return;
            }
        } else if (ss_state.dd_state == DD_CASCADE_OPEN) {
            const dd_menu_t *casc = ss_state.dd_main->items[ss_state.dd_main_idx].cascade;
            switch (sc) {
            case 0x48: dd_move(casc, &ss_state.dd_cascade_idx, -1); return;
            case 0x50: dd_move(casc, &ss_state.dd_cascade_idx, +1); return;
            case 0x4B:   /* ← 부모 복귀 */
                ss_state.dd_state = DD_OPEN;
                ss_state.dirty = TRUE;
                return;
            default: return;
            }
        }
        return;
    }
    UINT8 sc = (UINT8)(key & 0xFF);
    if (sc == 0x01) {           /* Esc */
        if (ss_state.dd_state == DD_CASCADE_OPEN) {
            ss_state.dd_state = DD_OPEN;
            ss_state.dirty = TRUE;
        } else {
            dd_close();
        }
        return;
    }
    if (sc == 0x1C) {           /* Enter */
        dd_activate_current();
        return;
    }
}

/* 메뉴 박스 렌더링 — body 팔레트, 더블라인 frame, 선택 행 cyan 하이라이트,
 * grayed 항목 dark gray, separator 가로 줄, cascade 우측 ►. */
static void dd_draw_menu(surface_t *s, const dd_menu_t *menu,
                        UINT32 box_x, UINT32 box_y, UINT8 sel_idx)
{
    UINT32 w = dd_menu_width(menu);
    UINT32 h = menu->n_items + 2;   /* + 상하 border */

    /* 그림자 (오른쪽 + 아래 1 cell). */
    ui_fill_rect(s, (box_x + 1) * UI_CELL_W, (box_y + h) * UI_CELL_H,
                 w * UI_CELL_W, UI_CELL_H, CGA_DARK_GRAY);
    ui_fill_rect(s, (box_x + w) * UI_CELL_W, (box_y + 1) * UI_CELL_H,
                 UI_CELL_W, h * UI_CELL_H, CGA_DARK_GRAY);

    /* 본체 fill */
    ui_fill_rect(s, box_x * UI_CELL_W, box_y * UI_CELL_H,
                 w * UI_CELL_W, h * UI_CELL_H, UI_PAL_BODY_BG);

    /* 더블라인 border */
    UINT32 px_l = box_x * UI_CELL_W;
    UINT32 px_r = (box_x + w - 1) * UI_CELL_W;
    UINT32 py_t = box_y * UI_CELL_H;
    UINT32 py_b = (box_y + h - 1) * UI_CELL_H;
    ui_draw_char(s, px_l, py_t, 0xC9, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    ui_draw_char(s, px_r, py_t, 0xBB, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    ui_draw_char(s, px_l, py_b, 0xC8, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    ui_draw_char(s, px_r, py_b, 0xBC, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    for (UINT32 c = 1; c < w - 1; c++) {
        ui_draw_char(s, (box_x + c) * UI_CELL_W, py_t, 0xCD, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
        ui_draw_char(s, (box_x + c) * UI_CELL_W, py_b, 0xCD, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    }
    for (UINT32 r = 1; r < h - 1; r++) {
        ui_draw_char(s, px_l, (box_y + r) * UI_CELL_H, 0xBA, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
        ui_draw_char(s, px_r, (box_y + r) * UI_CELL_H, 0xBA, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    }

    /* 항목들 */
    for (UINT8 i = 0; i < menu->n_items; i++) {
        const dd_item_t *it = &menu->items[i];
        UINT32 row = box_y + 1 + i;

        if (it->kind == DD_SEPARATOR) {
            /* ╠══════╣ — 좌우 border 위에 connector + 가운데 ═ */
            ui_draw_char(s, px_l, row * UI_CELL_H, 0xCC, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
            ui_draw_char(s, px_r, row * UI_CELL_H, 0xB9, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
            for (UINT32 c = 1; c < w - 1; c++) {
                ui_draw_char(s, (box_x + c) * UI_CELL_W, row * UI_CELL_H,
                             0xCD, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
            }
            continue;
        }

        BOOLEAN grayed = (it->is_grayed && it->is_grayed());
        BOOLEAN selected = (i == sel_idx);
        UINT32 bg = (selected && !grayed) ? UI_PAL_SELECT_BG : UI_PAL_BODY_BG;
        UINT32 fg;
        if (selected && !grayed) fg = UI_PAL_SELECT_TEXT;
        else if (grayed)         fg = CGA_DARK_GRAY;
        else                     fg = UI_PAL_BODY_TEXT;

        /* 행 내부 (border 안쪽) fill */
        ui_fill_rect(s, (box_x + 1) * UI_CELL_W, row * UI_CELL_H,
                     (w - 2) * UI_CELL_W, UI_CELL_H, bg);

        /* Label — 좌측 1 cell padding 후 */
        ui_draw_string(s, box_x + 2, row, it->label, fg, bg);

        /* 우측 hint — shortcut 또는 cascade marker ► */
        if (it->kind == DD_CASCADE) {
            ui_draw_char(s, (box_x + w - 2) * UI_CELL_W, row * UI_CELL_H,
                         0x10, fg, bg);
        } else if (it->shortcut) {
            UINT32 sl = dd_strlen(it->shortcut);
            ui_draw_string(s, box_x + w - 2 - sl, row, it->shortcut, fg, bg);
        }
    }
}

static void draw_manage_dropdown(surface_t *s)
{
    if (ss_state.dd_state == DD_CLOSED) return;

    dd_draw_menu(s, ss_state.dd_main, DD_MAIN_X, DD_MAIN_Y, ss_state.dd_main_idx);

    if (ss_state.dd_state == DD_CASCADE_OPEN) {
        const dd_item_t *parent =
            &ss_state.dd_main->items[ss_state.dd_main_idx];
        if (parent->cascade) {
            UINT32 main_w = dd_menu_width(ss_state.dd_main);
            UINT32 casc_x = DD_MAIN_X + main_w;
            UINT32 casc_y = DD_MAIN_Y + 1 + ss_state.dd_main_idx;
            dd_draw_menu(s, parent->cascade, casc_x, casc_y, ss_state.dd_cascade_idx);
        }
    }
}

/* Modal dismiss 후 분기 — Setup 의 pending_action 패턴 그대로. */
static void consume_pending_op(void)
{
    if (ss_state.pending_op == SS_PENDING_NONE) return;
    if (ui_modal_is_visible()) return;

    ss_pending_op_t op = ss_state.pending_op;
    ss_state.pending_op = SS_PENDING_NONE;
    if (ui_modal_was_cancelled()) {
        ss_state.dirty = TRUE;
        return;
    }

    switch (op) {
    case SS_PENDING_OVERWRITE:
        do_save_to(ss_state.pending_engine_slot, ss_state.pending_label);
        break;
    case SS_PENDING_LOAD:
        do_load_engine_slot(ss_state.pending_engine_slot);
        break;
    case SS_PENDING_GUARD_INFO:
        ss_state.pending_op = SS_PENDING_LOAD_FORCE;
        /* ≤ 50 chars: a body wider than the modal (MODAL_MAX_W 60) is not drawn at all. */
        ui_modal_confirm("Restore Anyway?", "Files on the disk may be damaged. Restore anyway?");
        break;
    case SS_PENDING_LOAD_FORCE:
        serial_printf("[ui-snapshot] slot %d: disk guard overridden by the user\n",
                      (INT64)ss_state.pending_engine_slot);
        snapshot_force_disk_guard_once();
        do_load_engine_slot(ss_state.pending_engine_slot);
        break;
    case SS_PENDING_DELETE:
        do_remove_snapshot();
        break;
    default:
        break;
    }
}

/* ================================================================== */
/* Public API                                                          */
/* ================================================================== */

void ui_snapshot_enter(void)
{
    ss_state.exit_request = UI_SNAPSHOT_EXIT_NONE;
    ss_state.selected     = 0;
    ss_state.scroll_top   = 0;
    ss_state.focus        = SS_FOCUS_LIST;
    ss_state.button_focus = SS_BTN_LOAD;
    ss_state.naming_active = FALSE;
    ss_state.naming_len    = 0;
    ss_state.naming_buf[0] = 0;
    ss_state.dd_state      = DD_CLOSED;
    ss_state.dd_main       = NULL;
    ss_enumerate();
    capture_guest_surface();
    /* 동기 렌더 — Setup 의 ui_setup_enter→draw_all 패턴.  미루면 첫 프레임
     * 동안 LAYER_HYPERVISOR_ONLY 가 stale 픽셀을 풀스크린으로 늘려 화면이
     * 한 프레임 깨진다. */
    render();
    ss_state.dirty = FALSE;
    serial_print("[ui-snapshot] enter\n");
}

void ui_snapshot_leave(void)
{
    ss_state.dirty        = FALSE;
    ss_state.exit_request = UI_SNAPSHOT_EXIT_NONE;
    serial_print("[ui-snapshot] leave\n");
}

void ui_snapshot_handle_key(UINT16 key, BOOLEAN down)
{
    if (!down) return;

    /* Naming 모드 (Save 전 이름 입력 / Rename) — 전용 modal 이라
     * ui_modal_is_visible 라우팅 외, 자체 핸들러로 흡수. */
    if (ss_state.naming_active) {
        naming_handle_key(key);
        return;
    }

    /* Manage dropdown 활성 시 키 흡수. */
    if (dd_is_open()) {
        dd_handle_key(key);
        return;
    }

    /* F10 / Alt 단독 → Manage dropdown 진입.  scancode 0x44 = F10. */
    if (!KBD_KEY_IS_E0(key) && (key & 0xFF) == 0x44) {
        dd_open_manage();
        return;
    }

    /* ui_modal 이 떠 있으면 key 는 ui_modal_handle_key 가 흡수 (host
     * ui_tick 라우팅).  여기로 안 들어옴. */

    if (KBD_KEY_IS_E0(key)) {
        switch (KBD_KEY_CODE(key)) {
        case 0x48:   /* ↑ */
            if (ss_state.focus == SS_FOCUS_BUTTON) {
                /* 버튼 영역 ↑ = 위에 있는 슬롯 리스트로 복귀.  버튼이 가로
                 * 배치라 ↑↓ 로 버튼 간 이동은 부자연 (← → 가 그 역할). */
                focus_to_list();
            } else if (kbd_dev_is_pressed(0x2A) || kbd_dev_is_pressed(0x36)) {
                /* Shift+↑ — Move selected row up by one. */
                on_move_up();
            } else {
                on_navigate(-1);
            }
            return;
        case 0x50:   /* ↓ */
            if (ss_state.focus == SS_FOCUS_BUTTON) {
                /* 버튼 아래엔 더 없음 — noop. */
                return;
            }
            if (kbd_dev_is_pressed(0x2A) || kbd_dev_is_pressed(0x36)) {
                /* Shift+↓ — Move selected row down by one. */
                on_move_down();
            } else {
                on_navigate(+1);
            }
            return;
        case 0x4D:   /* → */
            if (ss_state.focus == SS_FOCUS_LIST) {
                focus_to_button();
            } else if (ss_state.button_focus == SS_BTN_LOAD &&
                       load_btn_visible()) {
                /* 버튼 영역 내 → 다음 버튼 (Load → Save Here). */
                ss_state.button_focus = SS_BTN_SAVE;
                ss_state.dirty = TRUE;
            }
            /* 이미 우측 끝 (Save Here) 면 noop — wrap 안 함. */
            return;
        case 0x4B:   /* ← */
            if (ss_state.focus == SS_FOCUS_BUTTON) {
                if (ss_state.button_focus == SS_BTN_SAVE &&
                    load_btn_visible()) {
                    /* Save Here → Load (좌측 버튼). */
                    ss_state.button_focus = SS_BTN_LOAD;
                    ss_state.dirty = TRUE;
                } else {
                    /* 좌측 끝 버튼 (Load) 또는 single button (Save Here only)
                     * 에서 ← = 슬롯 리스트 복귀. */
                    focus_to_list();
                }
            }
            return;
        case 0x49: on_navigate(-(INT32)LIST_VIS_ROWS);       return;  /* PgUp */
        case 0x51: on_navigate(+(INT32)LIST_VIS_ROWS);       return;  /* PgDn */
        case 0x47: on_navigate(-(INT32)ss_total_slots());    return;  /* Home */
        case 0x4F: on_navigate(+(INT32)ss_total_slots());    return;  /* End */
        case 0x53: on_delete();                              return;  /* Del */
        default: return;
        }
    }

    UINT8 sc = (UINT8)(key & 0xFF);
    switch (sc) {
    case 0x3B: show_help();               return;  /* F1 — General Help */
    case 0x1C: on_enter();                return;  /* Enter */
    case 0x1F: on_save_here();            return;  /* S */
    case 0x26: on_load();                 return;  /* L */
    case 0x13: on_rename();               return;  /* R */
    /* A 키 폐기 — `[+]` 행 선택 + Enter 가 Add Snapshot 진입로. */
    case 0x0F:                                     /* Tab — 영역 순환 */
        if (ss_state.focus == SS_FOCUS_LIST) {
            focus_to_button();
        } else {
            /* Button 모드: 2 버튼이면 토글, 1 버튼이면 List 로 복귀. */
            if (load_btn_visible()) {
                ss_state.button_focus = (ss_state.button_focus == SS_BTN_LOAD)
                                      ? SS_BTN_SAVE : SS_BTN_LOAD;
                ss_state.dirty = TRUE;
            } else {
                focus_to_list();
            }
        }
        return;
    default: return;
    }
}

BOOLEAN ui_snapshot_handle_escape(void)
{
    /* Naming 모달 활성 — Esc 가 naming 취소 (snapshot UI 안 닫음). */
    if (ss_state.naming_active) {
        ss_state.naming_active = FALSE;
        ss_state.naming_len    = 0;
        ss_state.naming_buf[0] = 0;
        ss_state.dirty = TRUE;
        return TRUE;
    }
    /* Manage dropdown 활성 — Esc 가 dropdown 닫기 (snapshot UI 유지). */
    if (dd_is_open()) {
        if (ss_state.dd_state == DD_CASCADE_OPEN) {
            ss_state.dd_state = DD_OPEN;
        } else {
            dd_close();
        }
        ss_state.dirty = TRUE;
        return TRUE;
    }
    /* ui_modal 은 ui_modal_handle_key 가 Esc 먼저 흡수.  여기까지 오면 Esc
     * = 풀스크린 폼 닫기 (호출자 ui_tick 이 처리). */
    return FALSE;
}

void ui_snapshot_tick(void)
{
    consume_pending_op();

    if (ss_state.dirty) {
        render();
        ss_state.dirty = FALSE;
    }
}

ui_snapshot_exit_t ui_snapshot_consume_exit_request(void)
{
    ui_snapshot_exit_t r = ss_state.exit_request;
    ss_state.exit_request = UI_SNAPSHOT_EXIT_NONE;
    return r;
}

/* ================================================================== */
/* Mouse                                                               */
/* ================================================================== */

typedef enum {
    BTN_HIT_NONE = 0,
    BTN_HIT_SAVE,
    BTN_HIT_LOAD,
} btn_hit_t;

static btn_hit_t hit_test_button(INT32 px, INT32 py)
{
    INT32 y_min = (INT32)(BTN_ROW * UI_CELL_H);
    INT32 y_max = (INT32)((BTN_ROW + 1) * UI_CELL_H);
    if (py < y_min || py >= y_max) return BTN_HIT_NONE;

    UINT32 sc = save_btn_col();
    INT32 s_min = (INT32)(sc * UI_CELL_W);
    INT32 s_max = (INT32)((sc + BTN_SAVE_W) * UI_CELL_W);
    if (px >= s_min && px < s_max) return BTN_HIT_SAVE;

    if (load_btn_visible()) {
        UINT32 lc = load_btn_col();
        INT32 l_min = (INT32)(lc * UI_CELL_W);
        INT32 l_max = (INT32)((lc + BTN_LOAD_W) * UI_CELL_W);
        if (px >= l_min && px < l_max) return BTN_HIT_LOAD;
    }
    return BTN_HIT_NONE;
}

/* (px, py) 가 슬롯 리스트 안의 어느 행 위인지.  바깥이면 -1. */
static INT32 hit_test_list_row(INT32 px, INT32 py)
{
    INT32 x_min = (INT32)(LIST_X_FIRST * UI_CELL_W);        /* 박스 내부 좌측 시작 */
    INT32 x_max = (INT32)((LIST_X_LAST + 1) * UI_CELL_W);   /* 박스 내부 우측 끝 */
    if (px < x_min || px >= x_max) return -1;

    INT32 y_min = (INT32)(LIST_ROW_FIRST * UI_CELL_H);
    INT32 y_max = (INT32)((LIST_ROW_LAST + 1) * UI_CELL_H);
    if (py < y_min || py >= y_max) return -1;

    UINT32 row    = (UINT32)((py - y_min) / (INT32)UI_CELL_H);
    UINT32 idx    = ss_state.scroll_top + row;
    if (idx >= ss_total_slots()) return -1;
    return (INT32)idx;
}

/* 메뉴바 "Manage" 라벨 hit-test (row 0, cols 1..6). */
static BOOLEAN hit_test_menubar_manage(INT32 px, INT32 py)
{
    INT32 row = py / (INT32)UI_CELL_H;
    INT32 col = px / (INT32)UI_CELL_W;
    return row == 0 && col >= 1 && col <= 6;
}

/* Dropdown hit-test.  out_in_cascade: TRUE 면 cascade item idx, FALSE 면
 * main item idx.  반환 -1 = dropdown 영역 밖. */
static INT32 hit_test_dropdown(INT32 px, INT32 py, BOOLEAN *out_in_cascade)
{
    if (ss_state.dd_state == DD_CLOSED) return -1;
    INT32 row = py / (INT32)UI_CELL_H;
    INT32 col = px / (INT32)UI_CELL_W;

    UINT32 mw = dd_menu_width(ss_state.dd_main);
    UINT32 mh = ss_state.dd_main->n_items + 2;
    INT32  mx = DD_MAIN_X;
    INT32  my = DD_MAIN_Y;

    if (col >= mx && col < mx + (INT32)mw &&
        row >= my && row < my + (INT32)mh) {
        INT32 idx = row - my - 1;
        if (idx < 0 || idx >= (INT32)ss_state.dd_main->n_items) return -1;
        *out_in_cascade = FALSE;
        return idx;
    }

    if (ss_state.dd_state == DD_CASCADE_OPEN) {
        const dd_item_t *parent = &ss_state.dd_main->items[ss_state.dd_main_idx];
        if (parent->cascade) {
            UINT32 cw = dd_menu_width(parent->cascade);
            UINT32 ch = parent->cascade->n_items + 2;
            INT32  cx = mx + (INT32)mw;
            INT32  cy = my + 1 + ss_state.dd_main_idx;
            if (col >= cx && col < cx + (INT32)cw &&
                row >= cy && row < cy + (INT32)ch) {
                INT32 idx = row - cy - 1;
                if (idx < 0 || idx >= (INT32)parent->cascade->n_items) return -1;
                *out_in_cascade = TRUE;
                return idx;
            }
        }
    }
    return -1;
}

void ui_snapshot_handle_hover(INT32 px, INT32 py)
{
    /* Naming 중엔 hover 가 슬롯 선택을 옮기지 않게 — 모달 흡수. */
    if (ss_state.naming_active) return;

    /* Dropdown 열려있으면 그 안에서만 hover 작동, 밖은 흡수. */
    if (dd_is_open()) {
        BOOLEAN in_cascade = FALSE;
        INT32 idx = hit_test_dropdown(px, py, &in_cascade);
        if (idx < 0) return;
        const dd_menu_t *menu = in_cascade
            ? ss_state.dd_main->items[ss_state.dd_main_idx].cascade
            : ss_state.dd_main;
        const dd_item_t *it = &menu->items[idx];
        if (it->kind == DD_SEPARATOR) return;
        if (it->is_grayed && it->is_grayed()) return;
        if (in_cascade) {
            if (ss_state.dd_cascade_idx != (UINT8)idx) {
                ss_state.dd_cascade_idx = (UINT8)idx;
                ss_state.dirty = TRUE;
            }
        } else {
            if (ss_state.dd_main_idx != (UINT8)idx) {
                ss_state.dd_main_idx = (UINT8)idx;
                /* main 항목 바뀌면 cascade 닫음. */
                if (ss_state.dd_state == DD_CASCADE_OPEN)
                    ss_state.dd_state = DD_OPEN;
                ss_state.dirty = TRUE;
            }
            /* cascade 트리거 위에 들어오면 자동 expand (TV 후기 idiom). */
            if (it->kind == DD_CASCADE && ss_state.dd_state == DD_OPEN)
                dd_open_cascade_from_current();
        }
        return;
    }

    /* 슬롯 리스트 hover-follow 폐기 — 마우스로 슬롯 N 선택 후 버튼 향해
     * 이동 시 다른 슬롯이 의도 없이 선택되는 문제 회피.  선택은 클릭
     * (또는 키보드) 으로만.  TV 정통 컨벤션 (Norton Commander 등). */
    (void)px;
    (void)py;
}

/* 더블클릭 검출 — 같은 슬롯 위 두 번째 left click 이 임계 시간 이내. */
#define DOUBLE_CLICK_THRESHOLD_US  500000ULL

static UINT64  last_click_tsc;
static UINT32  last_click_slot;
static BOOLEAN last_click_valid;

BOOLEAN ui_snapshot_handle_click(INT32 px, INT32 py, UINT8 button)
{
    /* Dropdown 활성 시 우클릭 = 닫기 (exit 안 됨).  좌클릭은 hit-test. */
    if (dd_is_open()) {
        if (button == 1) {
            dd_close();
            return TRUE;
        }
        if (button == 0) {
            BOOLEAN in_cascade = FALSE;
            INT32 idx = hit_test_dropdown(px, py, &in_cascade);
            if (idx < 0) {
                /* dropdown 밖 클릭 — 메뉴바 Manage 라벨 클릭이면 toggle,
                 * 그 외는 close. */
                if (hit_test_menubar_manage(px, py)) dd_close();
                else                                  dd_close();
                return TRUE;
            }
            const dd_menu_t *menu = in_cascade
                ? ss_state.dd_main->items[ss_state.dd_main_idx].cascade
                : ss_state.dd_main;
            const dd_item_t *it = &menu->items[idx];
            if (it->kind == DD_SEPARATOR) return TRUE;
            if (it->is_grayed && it->is_grayed()) return TRUE;
            /* Main 메뉴의 CASCADE 항목 (Quick 등) 클릭은 무시 — cascade 는
             * hover 로만 expand, 실제 액션은 cascade 안 sub-항목 클릭으로만.
             * (state 가 CASCADE_OPEN 이면 dd_activate_current 가 cascade 의
             * 현재 항목 on_activate 를 fire 해서 의도치 않은 동작 유발.) */
            if (!in_cascade && it->kind == DD_CASCADE) return TRUE;
            if (in_cascade) ss_state.dd_cascade_idx = (UINT8)idx;
            else            ss_state.dd_main_idx    = (UINT8)idx;
            dd_activate_current();
            return TRUE;
        }
        return TRUE;
    }

    /* Naming 모달 활성 — 우클릭은 naming cancel (다른 모달과 일관, 앱
     * exit 안 됨).  좌클릭 등은 모두 흡수. */
    if (ss_state.naming_active) {
        if (button == 1) {
            ss_state.naming_active = FALSE;
            ss_state.naming_len    = 0;
            ss_state.naming_cursor = 0;
            ss_state.naming_buf[0] = 0;
            ss_state.dirty = TRUE;
        }
        return TRUE;
    }

    if (button == 1) return FALSE;   /* 우클릭 = exit (호출자 처리) */
    if (button != 0) return TRUE;

    /* 메뉴바 "Manage" 라벨 클릭 → dropdown 열기. */
    if (hit_test_menubar_manage(px, py)) {
        dd_open_manage();
        return TRUE;
    }

    /* 버튼 클릭 우선 처리.  포커스도 그 버튼으로 옮기고 액션 호출. */
    btn_hit_t btn = hit_test_button(px, py);
    if (btn != BTN_HIT_NONE) {
        last_click_valid = FALSE;
        ss_state.focus = SS_FOCUS_BUTTON;
        if (btn == BTN_HIT_SAVE) {
            ss_state.button_focus = SS_BTN_SAVE;
            ss_state.dirty = TRUE;
            on_save_here();
        } else if (btn == BTN_HIT_LOAD) {
            ss_state.button_focus = SS_BTN_LOAD;
            ss_state.dirty = TRUE;
            on_load();
        }
        return TRUE;
    }

    INT32 hit = hit_test_list_row(px, py);
    if (hit < 0) {
        /* 빈 영역 클릭 — 더블클릭 chain reset. */
        last_click_valid = FALSE;
        return TRUE;
    }

    /* 리스트 클릭 = 포커스도 LIST 로. */
    if (ss_state.focus != SS_FOCUS_LIST) focus_to_list();

    UINT32  hit_idx = (UINT32)hit;
    UINT64  now     = tsc_rdtsc();
    BOOLEAN dbl     = FALSE;
    if (last_click_valid && last_click_slot == hit_idx) {
        UINT64 elapsed = tsc_to_us(now - last_click_tsc);
        if (elapsed <= DOUBLE_CLICK_THRESHOLD_US) dbl = TRUE;
    }

    ss_state.selected = hit_idx;
    clamp_scroll();
    ss_state.dirty = TRUE;

    if (dbl) {
        last_click_valid = FALSE;
        on_enter();   /* filled = Load, empty = Save Here */
    } else {
        last_click_valid = TRUE;
        last_click_slot  = hit_idx;
        last_click_tsc   = now;
    }
    return TRUE;
}

/* ================================================================== */
/* Quick Save / Quick Load — UI 진입 없이 호출 가능                      */
/* ================================================================== */

BOOLEAN ui_snapshot_quick_progress_active(void)
{
    return ss_state.quick_progress_active;
}

/* Quick save/load 는 RUNNING 모드에서 직접 호출되어 ACTIVE 의 TSC freeze
 * 를 거치지 않는다.  7-8 초 호스트 점유 동안 PIT / RTC periodic 등이
 * tsc_now() 기준으로 누적되면 resume 후 pending IRQ 폭주.
 * tsc_pause_begin/end 로 명시적으로 가상 시간 동결.
 *
 * Progress modal 은 게스트 모드 위 오버레이로 표시 — quick_progress_active
 * = TRUE 가 ui_layer() 를 LAYER_OVERLAY 로 강제, snap_progress_cb 가
 * modal-only render path 로 분기. */
/* Quick 경로의 progress modal 종료 — 다음 compositor frame 에서 modal rect
 * 가 게스트 픽셀로 자연 복원되도록 hypervisor_surface.used 를 비우고 layer
 * 가 GUEST_ONLY 로 전환되게 quick_progress_active 를 끈다.  layer 전환
 * 자체는 compositor 가 last_layer 추적으로 첫 프레임 force-full 처리. */
static void quick_progress_finish(void)
{
    ss_state.save_in_progress      = FALSE;
    ss_state.load_in_progress      = FALSE;
    ss_state.quick_progress_active = FALSE;
    snapshot_set_progress_cb(NULL, NULL);
    hypervisor_surface.used.x = 0;
    hypervisor_surface.used.y = 0;
    hypervisor_surface.used.w = 0;
    hypervisor_surface.used.h = 0;
}

void ui_snapshot_quick_save(void)
{
    tsc_pause_begin();
    /* 현재 게스트 모드 — vga_describe_mode() 로 정식 분류 (VBE/VGA-gfx/Text).
     * VM 가 아직 초기화 안 된 단계라면 kind=UNKNOWN, w=h=0. */
    vga_mode_info_t mode;
    vga_describe_mode(&mode);
    snapshot_set_pending_meta("Quick", mode.kind, mode.bpp, mode.w, mode.h);

    /* Progress modal — 게스트 위 오버레이.  baseline 은 RLE 통과 후 실 byte
     * 합 estimate. */
    ss_state.save_in_progress      = TRUE;
    ss_state.cancel_requested      = FALSE;
    ss_state.progress_bytes        = 0;
    ss_state.progress_total        = snapshot_estimate_save_bytes();
    ss_state.quick_progress_active = TRUE;
    snapshot_set_progress_cb(snap_progress_cb, NULL);

    EFI_STATUS st = snapshot_save_on_vcpu(0);
    quick_progress_finish();
    tsc_pause_end();

    if (EFI_ERROR(st)) {
        if (st == EFI_ABORTED)
            ui_toast_show("Quick save cancelled");
        else
            ui_toast_show("Quick save failed");
        serial_printf("[ui-snapshot] quick_save failed: 0x%lx\n", (UINT64)st);
    } else {
        ui_toast_show("Quick saved");
    }
}

void ui_snapshot_quick_load(void)
{
    if (!snapshot_slot_valid(0)) {
        ui_toast_show("Quick: empty");
        return;
    }
    /* Stale (older-build) 검사 — engine 의 reject 도 동작하지만 사용자
     * 친화적 메시지로 사전 차단. */
    snapshot_metadata_t md;
    if (snapshot_peek_metadata(0, &md) == EFI_SUCCESS &&
        md.valid && !md.compatible) {
        ui_toast_show("Quick: HW config mismatch");
        return;
    }
    /* §pool-gen — no forced restore from a hotkey: Snapshots ▸ Manage ▸ Quick ▸ Load offers it. */
    {
        static char why[320];
        if (snapshot_disk_guard_slot(0, why, sizeof why)) {
            serial_printf("[ui-snapshot] quick load refused (disk guard): %a\n", why);
            ui_toast_show("Quick: a disk changed - Manage > Quick > Load");
            return;
        }
    }

    UINT64 total = (md.valid ? md.file_size : 0);
    ss_state.load_in_progress      = TRUE;
    ss_state.cancel_requested      = FALSE;
    ss_state.progress_bytes        = 0;
    ss_state.progress_total        = total;
    ss_state.quick_progress_active = TRUE;
    snapshot_set_progress_cb(snap_progress_cb, NULL);

    tsc_pause_begin();
    EFI_STATUS st = snapshot_load_on_vcpu(0);
    quick_progress_finish();
    tsc_pause_end();

    if (EFI_ERROR(st)) {
        if (st == EFI_ABORTED)
            ui_toast_show("Quick load cancelled");
        else
            ui_toast_show("Quick load failed");
        serial_printf("[ui-snapshot] quick_load failed: 0x%lx\n", (UINT64)st);
    } else {
        ui_toast_show("Quick loaded");
    }
}

/* ===== §snap-progress — Quick Save / Load from the hotkey ===========================
 * The hotkey arrives on the host input thread.  Running the op there blocked that thread for the
 * whole save, so Esc could never arrive (a save of a few hundred MB takes seconds — 2026-11-22
 * user).  The input thread only posts; ui_tick (present thread) runs it.  While it runs, keys go
 * to the UI (ui_consumes_input → Esc cancels) and none reach the guest; afterwards the guest gets
 * the releases of what it still believes held (Ctrl · Alt of the chord). */
static volatile int g_quick_req;      /* 0 · 1 save · 2 load */
static volatile BOOLEAN g_quick_running;

void ui_request_quick_save(void) { __atomic_store_n(&g_quick_req, 1, __ATOMIC_RELEASE); }
void ui_request_quick_load(void) { __atomic_store_n(&g_quick_req, 2, __ATOMIC_RELEASE); }
BOOLEAN ui_snapshot_quick_busy(void) { return g_quick_running || g_quick_req != 0; }

void ui_snapshot_quick_tick(void)
{
    int op = __atomic_exchange_n(&g_quick_req, 0, __ATOMIC_ACQ_REL);
    if (!op) return;
    ui_mode_t m = ui_mode();
    if (m != UI_MODE_RUNNING && m != UI_MODE_PAUSED_NO_UI) {
        /* Setup · the Snapshot Manager · a host screen is up: its own full-screen paths own the
         * display (Manage ▶ Quick in the Snapshot Manager). */
        ui_toast_show(op == 1 ? "Quick Save: close this screen first"
                              : "Quick Load: close this screen first");
        return;
    }
    g_quick_running = TRUE;
    kbd_dev_set_guest_blocked(TRUE);
    if (op == 1) ui_snapshot_quick_save();
    else         ui_snapshot_quick_load();
    kbd_dev_set_guest_blocked(FALSE);
    /* Keys typed during the op went to the UI only (Esc) — drop what is left of them, and let the
     * guest release the chord's Ctrl · Alt it saw pressed. */
    ui_event_t ev;
    while (input_router_poll_ui_event(&ev)) { }
    kbd_dev_force_release(0x01);
    kbd_dev_emit_guest_held_breaks(i8042_inject_kbd_byte);
    i8042_raise_kbd_irq_now();
    g_quick_running = FALSE;
}
