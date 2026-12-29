/*
 * ui_screenshot.c — Screenshot Gallery 풀스크린 (Layer 3).
 *
 * 레이아웃 (docs/host/DESIGN-SCREENSHOT.md §갤러리 뷰어):
 *   Row 0      : 메뉴바 (V_iew, 우측 타이틀 "Screenshots")
 *   Row 1      : 외곽 GUI 캔버스 상단 ╔═╗ (BlueL)
 *   Rows 2..22 : 좌측 셀 리스트 (inner BODY box) + 우측 썸네일 + 메타
 *   Row 23     : 외곽 캔버스 하단 ╚═╝
 *   Row 24     : 핫키 스트립 (Enter View, Del Delete, F5 Refresh, Alt-X Exit)
 *
 * 현 단계 — chrome + 디렉토리 enum + 좌측 리스트 + 우측 메타 (Size/Date).
 * 썸네일 / 풀스크린 / Del / Layer·Dim 메타 (tEXt) 는 후속.
 */

#include "ui/ui_screenshot.h"
#include "ui/ui_draw.h"
#include "ui/ui_palette.h"
#include "ui/ui_modal.h"
#include "ui/ui_toast.h"
#include "ui/layer3_chrome.h"
#include "render/render_ctx.h"
#include "render/surface.h"
#include "driver/kbd_dev.h"
#include "driver/input_router.h"
#include "fs/meta.h"
#include "tools/png.h"
#include "tools/serial.h"
#include "tools/tsc.h"
#include "tools/vidcap.h"

#include <stdio.h>

#include <efilib.h>

/* ================================================================== */
/* Layout                                                              */
/* ================================================================== */

/* 화면 폭/높이 = UI_COLS / UI_ROWS (ui_draw.h).  메뉴바/핫키 행은
 * LAYER3_MENUBAR_ROW / LAYER3_HOTKEY_ROW (layer3_chrome.h). */
#define CANVAS_ROW_FIRST  1
#define CANVAS_ROW_LAST   23

/* 좌측 리스트 box.  SHOT###.PNG (11 char 고정) + "MM-DD HH:MM" (11 char) +
 * 마커/갭/패딩 = 콘텐츠 29 cell + 외곽 ║ 2 = 31 cell.  Snapshot 의 41 cell
 * 박스는 가변 라벨용이라 더 넓지만, 갤러리는 고정 이름 형식이라 31 cell
 * 으로 충분.  남는 폭은 우측 썸네일을 키우는 데 사용 (2026-05-14). */
#define LIST_BOX_COL      2
#define LIST_BOX_W        31    /* cols 2..32 */
#define LIST_BOX_ROW      2
#define LIST_BOX_H        21    /* rows 2..22 */

#define LIST_X_FIRST      (LIST_BOX_COL + 1)
#define LIST_X_LAST       (LIST_BOX_COL + LIST_BOX_W - 2)
#define LIST_INNER_W      (LIST_BOX_W - 2)
#define LIST_ROW_FIRST    (LIST_BOX_ROW + 1)
#define LIST_ROW_LAST     (LIST_BOX_ROW + LIST_BOX_H - 2)
#define LIST_VIS_ROWS     (LIST_ROW_LAST - LIST_ROW_FIRST + 1)
/* 라벨 시작 = `▶` 마커 +1.  snapshot 과 동일 패턴. */
#define LIST_X            (LIST_X_FIRST + 1)

/* 우측 영역.  좌측 박스 끝(col 32) + gap 1 = col 34 시작.  미리보기는
 * 정확히 360×200 px (픽셀 좌표, cell 그리드와 무관) — letterbox 검은
 * 여백으로 임의 종횡비 캡처 가운데 정렬.  메타는 cell 격자 정렬. */
#define THUMB_X_PX        (34 * UI_CELL_W + 3)  /* col 34 + 3px = 309 */
#define THUMB_Y_PX        (3  * UI_CELL_H - 1)  /* row 3 - 1px = 47 */
#define THUMB_W_PX        390
#define THUMB_H_PX        200

/* 메타는 픽셀 좌표 (썸네일 정렬에 미감 맞춤).  ui_draw_string_px 사용. */
#define META_X_PX         (34 * UI_CELL_W + 7)  /* col 34 + 7px = 313 */
#define META_Y_PX         (17 * UI_CELL_H - 1)  /* row 17 - 1px = 271 */
#define META_VSTEP        UI_CELL_H
#define META_COLON_DX     (8  * UI_CELL_W)
#define META_VALUE_DX     (10 * UI_CELL_W)

/* 우하단 View 버튼 (snapshot 의 Save Here / Load 와 같은 시각 anchor).
 * 단일 버튼 — Delete 는 fatal 이라 버튼으로 광고하지 않음. */
#define BTN_ROW           21
#define BTN_SHADOW_ROW    22
#define BTN_RIGHT_COL     75
#define VIEW_BTN_W        6   /* " View " = 4 + 2 cell padding */

/* 풀스크린 콘텐츠 영역 — 메뉴바 row 0 / 핫키 row 24 사이.
 *   rows 1..23 = 23 row = 368 px, cols 0..79 = 720 px */
#define FULL_X            0
#define FULL_Y            UI_CELL_H
#define FULL_W            (UI_COLS * UI_CELL_W)
#define FULL_H            ((UI_ROWS - 2) * UI_CELL_H)

/* ================================================================== */
/* Directory enumeration                                               */
/* ================================================================== */

/* meta 의 디렉토리 enumerate 결과를 보관.  1000 슬롯 캡쳐 한도와 매칭.
 * 메모리: 1000 * sizeof(entry) = ~24 KB — pool 풀로 충분. */
#define ENTRIES_MAX       1000

typedef struct {
    char    name[16];      /* "SHOT042.PNG" · "VID007-02.MKV" + NUL */
    UINT64  size;
    UINT32  dos_datetime;  /* (fdate << 16) | ftime — 정렬 키 + 표시용 */
} entry_t;

static entry_t entries[ENTRIES_MAX];
static UINT32  entry_count;

/* ================================================================== */
/* State                                                               */
/* ================================================================== */

/* 풀스크린 sub-state.  GRID = 그리드 (default), FULL_FIT/FULL_11 = 풀스크린
 * 단일 뷰의 두 모드.  Esc 는 FULL_* → GRID, GRID → (handle_escape FALSE
 * 반환 → ui.c 가 SETUP 으로 pop). */
typedef enum {
    SS_VIEW_GRID = 0,
    SS_VIEW_FULL_FIT,
    SS_VIEW_FULL_11,
} ss_view_t;

/* Modal dismiss 후 분기할 액션 — snapshot pending_op 패턴 미러.  Del 모달
 * confirm 시 do_delete 발동. */
typedef enum {
    SS_PENDING_NONE = 0,
    SS_PENDING_DELETE,
} ss_pending_op_t;

/* Focus 영역 — snapshot 패턴 미러.  Tab / 화살표로 LIST ↔ BUTTON.
 * View 버튼 1개라 LIST + → = BUTTON, BUTTON + ← / ↑ = LIST. */
typedef enum {
    SS_FOCUS_LIST = 0,
    SS_FOCUS_BUTTON,
} ss_focus_t;

/* F_ile dropdown — snapshot 의 M_anage 인프라 단순화 (no cascade,
 * separator + grayed Export 자리만). */
typedef enum {
    DD_ACTION = 0,
    DD_SEPARATOR,
} dd_kind_t;

typedef struct {
    dd_kind_t   kind;
    const char *label;
    const char *shortcut;   /* 우측 hint, NULL 가능 */
    BOOLEAN   (*is_grayed)(void);
    void      (*on_activate)(void);
} dd_item_t;

typedef enum {
    DD_CLOSED = 0,
    DD_OPEN,
} dd_state_t;

static struct {
    BOOLEAN                dirty;
    ui_screenshot_exit_t   exit_request;
    UINT32                 selected;     /* 0..entry_count-1, 빈 디렉토리면 0 */
    UINT32                 scroll_top;   /* 가시 영역의 첫 entry 인덱스 */
    ss_view_t              view;
    ss_focus_t             focus;        /* grid 모드에서만 의미 */
    INT32                  vx, vy;       /* 1:1 viewport 좌상단 (src 좌표) */
    ss_pending_op_t        pending_op;
    UINT32                 pending_index; /* Del 대상 entry 인덱스 (모달 띄울 때 저장) */
    char                   pending_name[16];

    dd_state_t             dd_state;
    UINT8                  dd_idx;        /* 현재 선택 dropdown 항목 */

    /* 1:1 모드 pan-by-drag (Photoshop hand tool 패턴). */
    BOOLEAN                drag_active;
    INT32                  drag_last_cx;
    INT32                  drag_last_cy;
} ss_state;

/* lazy-decoded 캐시 — 현재 선택 entry 의 디코드 결과.  lodepng arena 안에
 * 살아있고, 다음 디코드 직전에 png_release 로 invalidate. */
static struct {
    BOOLEAN  valid;
    UINT32   for_index;
    UINT32  *rgba;              /* 0x00RRGGBB packed, stride = w */
    UINT32   w, h;
    char     dim_text[24];      /* tEXt Dimensions 또는 w×h fallback */
    char     len_text[16];      /* video mode: the recording's length */
    char     fmt_text[24];      /* video mode: "H.264 + FLAC" */
} ss_cache;

/* §vidcap — Open Video Folder… (DESIGN-VIDEO-CAPTURE §8): the same screen over the machine
 * folder's VIDEO/ — list (name · length · size · resolution) and delete; no viewer (a player is
 * bigger than this feature — the folder is plain files the user plays on another OS). */
static BOOLEAN ss_videos;
void ui_screenshot_set_videos(BOOLEAN on) { ss_videos = on; }
static const char *dir_path(void) { return ss_videos ? "/VIDEO" : "/SCREENSHOT"; }

/* ================================================================== */
/* Helpers                                                             */
/* ================================================================== */

static BOOLEAN ends_with_ci(const char *name, const char *ext);
static BOOLEAN ends_with_png(const char *name)
{
    if (ss_videos) return ends_with_ci(name, ".MKV") || ends_with_ci(name, ".MP4");
    UINTN n = 0;
    while (name[n]) n++;
    if (n < 4) return FALSE;
    char a = name[n - 4], b = name[n - 3], c = name[n - 2], d = name[n - 1];
    /* 8.3 FAT 는 대문자.  방어적으로 lower 도 받음. */
    if (a != '.') return FALSE;
    if (b != 'P' && b != 'p') return FALSE;
    if (c != 'N' && c != 'n') return FALSE;
    if (d != 'G' && d != 'g') return FALSE;
    return TRUE;
}

static UINT32 itoa_u(UINT32 n, char *buf, UINT32 cap)
{
    char tmp[12];
    UINT32 t = 0;
    if (n == 0) tmp[t++] = '0';
    while (n && t < sizeof(tmp)) { tmp[t++] = (char)('0' + n % 10); n /= 10; }
    UINT32 i = 0;
    while (t > 0 && i + 1 < cap) buf[i++] = tmp[--t];
    buf[i] = 0;
    return i;
}

static void put2(char *buf, UINT32 cap, UINT32 *i, UINT32 v)
{
    if (*i + 1 < cap) buf[(*i)++] = (char)('0' + (v / 10) % 10);
    if (*i + 1 < cap) buf[(*i)++] = (char)('0' +  v       % 10);
}

/* FILINFO 의 fdate/ftime 을 "MM-DD HH:MM" 으로 포매팅 (11 char + NUL).
 * 작년/이전 연도라도 동일 형식 — 갤러리 목록은 짧은 형식 우선. */
static void format_short_dt(char *buf, UINT32 cap, UINT32 dos_datetime)
{
    UINT16 fdate = (UINT16)(dos_datetime >> 16);
    UINT16 ftime = (UINT16)(dos_datetime & 0xFFFFu);
    UINT32 mo = (fdate >> 5) & 0x0F;
    UINT32 dy = fdate & 0x1F;
    UINT32 hh = (ftime >> 11) & 0x1F;
    UINT32 mm = (ftime >> 5)  & 0x3F;
    UINT32 i = 0;
    put2(buf, cap, &i, mo);
    if (i + 1 < cap) buf[i++] = '-';
    put2(buf, cap, &i, dy);
    if (i + 1 < cap) buf[i++] = ' ';
    put2(buf, cap, &i, hh);
    if (i + 1 < cap) buf[i++] = ':';
    put2(buf, cap, &i, mm);
    if (i < cap) buf[i] = 0; else buf[cap - 1] = 0;
}

/* "YYYY-MM-DD HH:MM" 풀 형식 (메타 패널용).  16 char + NUL. */
static void format_full_dt(char *buf, UINT32 cap, UINT32 dos_datetime)
{
    UINT16 fdate = (UINT16)(dos_datetime >> 16);
    UINT16 ftime = (UINT16)(dos_datetime & 0xFFFFu);
    UINT32 yr = 1980u + ((fdate >> 9) & 0x7F);
    UINT32 mo = (fdate >> 5) & 0x0F;
    UINT32 dy = fdate & 0x1F;
    UINT32 hh = (ftime >> 11) & 0x1F;
    UINT32 mm = (ftime >> 5)  & 0x3F;
    UINT32 i = 0;
    if (i + 4 < cap) {
        buf[i++] = (char)('0' + (yr / 1000) % 10);
        buf[i++] = (char)('0' + (yr / 100)  % 10);
        buf[i++] = (char)('0' + (yr / 10)   % 10);
        buf[i++] = (char)('0' +  yr         % 10);
    }
    if (i + 1 < cap) buf[i++] = '-';
    put2(buf, cap, &i, mo);
    if (i + 1 < cap) buf[i++] = '-';
    put2(buf, cap, &i, dy);
    if (i + 1 < cap) buf[i++] = ' ';
    put2(buf, cap, &i, hh);
    if (i + 1 < cap) buf[i++] = ':';
    put2(buf, cap, &i, mm);
    if (i < cap) buf[i] = 0; else buf[cap - 1] = 0;
}

/* 바이트 → "1.4 MB" / "823 KB" / "98 B" 표현.  소수점 1 자리 (MB 이상). */
static void format_size(UINT64 bytes, char *buf, UINT32 cap)
{
    UINT32 i = 0;
    if (bytes >= (1ull << 20)) {
        UINT32 mb_x10 = (UINT32)((bytes * 10u) >> 20);
        i += itoa_u(mb_x10 / 10, buf + i, cap - i);
        if (i + 1 < cap) buf[i++] = '.';
        if (i + 1 < cap) buf[i++] = (char)('0' + (mb_x10 % 10));
        const char *u = " MB";
        for (UINT32 k = 0; u[k] && i + 1 < cap; k++) buf[i++] = u[k];
    } else if (bytes >= 1024) {
        i += itoa_u((UINT32)(bytes >> 10), buf + i, cap - i);
        const char *u = " KB";
        for (UINT32 k = 0; u[k] && i + 1 < cap; k++) buf[i++] = u[k];
    } else {
        i += itoa_u((UINT32)bytes, buf + i, cap - i);
        const char *u = " B";
        for (UINT32 k = 0; u[k] && i + 1 < cap; k++) buf[i++] = u[k];
    }
    if (i < cap) buf[i] = 0; else buf[cap - 1] = 0;
}

static BOOLEAN str_eq(const char *a, const char *b)
{
    while (*a && *b && *a == *b) { a++; b++; }
    return *a == 0 && *b == 0;
}

static void str_copy(char *dst, UINT32 cap, const char *src)
{
    UINT32 i = 0;
    while (src[i] && i + 1 < cap) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}

static BOOLEAN ends_with_ci(const char *name, const char *ext)
{
    UINTN n = 0, m = 0;
    while (name[n]) n++;
    while (ext[m]) m++;
    if (n < m) return FALSE;
    for (UINTN i = 0; i < m; i++) {
        char a = name[n - m + i], b = ext[i];
        if (a >= 'a' && a <= 'z') a = (char)(a - 32);
        if (a != b) return FALSE;
    }
    return TRUE;
}

/* "/SCREENSHOT/SHOTnnn.PNG" · "/VIDEO/VIDnnn.MKV" 빌드. */
static void path_for(char *buf, UINT32 cap, const char *name)
{
    const char *prefix = ss_videos ? "/VIDEO/" : "/SCREENSHOT/";
    UINT32 i = 0;
    while (prefix[i] && i + 1 < cap) { buf[i] = prefix[i]; i++; }
    UINT32 j = 0;
    while (name[j] && i + 1 < cap) { buf[i++] = name[j++]; }
    buf[i] = 0;
}

/* ================================================================== */
/* Enumeration                                                         */
/* ================================================================== */

/* dos_datetime 내림차순 (최신 위로).  Tie-breaker = 파일명 알파벳 내림차순. */
static int entry_newer_than(const entry_t *a, const entry_t *b)
{
    if (a->dos_datetime != b->dos_datetime)
        return a->dos_datetime > b->dos_datetime;
    /* 동일 timestamp — 파일명 역순. */
    UINT32 i = 0;
    while (a->name[i] && b->name[i] && a->name[i] == b->name[i]) i++;
    return (UINT8)a->name[i] > (UINT8)b->name[i];
}

static void sort_entries(void)
{
    /* Insertion sort — 1000 entries × ~250 cmp avg = ms 단위. */
    for (UINT32 i = 1; i < entry_count; i++) {
        entry_t tmp = entries[i];
        UINT32 j = i;
        while (j > 0 && entry_newer_than(&tmp, &entries[j - 1])) {
            entries[j] = entries[j - 1];
            j--;
        }
        entries[j] = tmp;
    }
}

static void enumerate(void)
{
    entry_count = 0;
    if (!meta_is_mounted()) return;

    meta_dir_t *d = NULL;
    EFI_STATUS st = meta_opendir(dir_path(), &d);
    if (EFI_ERROR(st)) return;   /* 디렉토리 없으면 빈 상태로 둠 */

    for (;;) {
        meta_dirent_t e;
        BOOLEAN eof = FALSE;
        if (EFI_ERROR(meta_readdir(d, &e, &eof))) break;
        if (eof) break;
        if (e.is_dir) continue;
        if (!ends_with_png(e.name)) continue;
        if (entry_count >= ENTRIES_MAX) break;
        entry_t *out = &entries[entry_count++];
        UINT32 k = 0;
        while (k + 1 < sizeof(out->name) && e.name[k]) {
            out->name[k] = e.name[k]; k++;
        }
        out->name[k] = 0;
        out->size = e.size;
        out->dos_datetime = e.dos_datetime;
    }
    meta_closedir(d);
    sort_entries();
}

static void clamp_state(void)
{
    if (entry_count == 0) {
        ss_state.selected = 0;
        ss_state.scroll_top = 0;
        /* 빈 디렉토리엔 View 버튼 안 뜨므로 focus 도 LIST 로 강제 — Del 로
         * 마지막 항목 삭제 시 BUTTON 포커스 상태로 남으면 안 됨. */
        ss_state.focus = SS_FOCUS_LIST;
        return;
    }
    if (ss_state.selected >= entry_count) ss_state.selected = entry_count - 1;
    /* 선택이 가시 범위 밖이면 scroll_top 조정. */
    if (ss_state.selected < ss_state.scroll_top)
        ss_state.scroll_top = ss_state.selected;
    if (ss_state.selected >= ss_state.scroll_top + LIST_VIS_ROWS)
        ss_state.scroll_top = ss_state.selected - LIST_VIS_ROWS + 1;
    if (ss_state.scroll_top + LIST_VIS_ROWS > entry_count) {
        if (entry_count > LIST_VIS_ROWS)
            ss_state.scroll_top = entry_count - LIST_VIS_ROWS;
        else
            ss_state.scroll_top = 0;
    }
}

/* ================================================================== */
/* Decode cache                                                        */
/* ================================================================== */

/* PNG tEXt 콜백 — Dimensions 만 받음. */
static void png_text_cb(void *ctx, const char *key, const char *value)
{
    (void)ctx;
    if (str_eq(key, "Dimensions")) {
        str_copy(ss_cache.dim_text, sizeof(ss_cache.dim_text), value);
    }
}

static void invalidate_cache(void)
{
    ss_cache.valid = FALSE;
    ss_cache.rgba  = NULL;
    ss_cache.w = ss_cache.h = 0;
    ss_cache.dim_text[0] = 0;
    ss_cache.len_text[0] = ss_cache.fmt_text[0] = 0;
    png_release();
}

/* Lazy 디코드.  현재 선택 entry 와 캐시가 동기면 no-op.  실패 시 cache.valid
 * = FALSE — 호출자는 NULL 가드 (썸네일·풀스크린 모두 src=NULL 안전 처리). */
static void ensure_cache(void)
{
    if (entry_count == 0) {
        invalidate_cache();
        return;
    }
    if (ss_cache.valid && ss_cache.for_index == ss_state.selected) return;

    invalidate_cache();

    const entry_t *e = &entries[ss_state.selected];
    char path[40];
    path_for(path, sizeof(path), e->name);

    if (ss_videos) {                                     /* the container's header — no picture */
        UINT64 ms = 0; UINT32 w = 0, h = 0;
        if (vidcap_probe(path, &ms, &w, &h, ss_cache.fmt_text, sizeof ss_cache.fmt_text)) {
            UINT64 sec = ms / 1000;
            if (sec >= 3600) snprintf(ss_cache.len_text, sizeof ss_cache.len_text, "%u:%02u:%02u",
                                      (unsigned)(sec / 3600), (unsigned)(sec / 60 % 60), (unsigned)(sec % 60));
            else snprintf(ss_cache.len_text, sizeof ss_cache.len_text, "%u:%02u", (unsigned)(sec / 60), (unsigned)(sec % 60));
            if (w && h) snprintf(ss_cache.dim_text, sizeof ss_cache.dim_text, "%ux%u", (unsigned)w, (unsigned)h);
        } else snprintf(ss_cache.fmt_text, sizeof ss_cache.fmt_text, "(unreadable)");
        ss_cache.for_index = ss_state.selected;
        ss_cache.valid = TRUE;
        return;
    }

    meta_file_t *f = NULL;
    if (EFI_ERROR(meta_open(path, META_MODE_READ, &f))) return;

    UINTN sz = (UINTN)meta_size(f);
    if (sz == 0) { meta_close(f); return; }

    UINT8 *raw = (UINT8 *)png_arena_alloc(sz);
    if (!raw) { meta_close(f); png_release(); return; }
    UINTN read_n = 0;
    EFI_STATUS rst = meta_read(f, raw, sz, &read_n);
    meta_close(f);
    if (EFI_ERROR(rst) || read_n != sz) { png_release(); return; }

    /* 24bpp 디코드 + tEXt 콜백 (Layer/Dimensions 채움) */
    void *rgb24 = NULL;
    UINT32 w = 0, h = 0;
    if (EFI_ERROR(png_decode_rgb(raw, sz, &rgb24, &w, &h,
                                 png_text_cb, NULL))) {
        png_release();
        return;
    }

    /* 32bpp packed UINT32 (0x00RRGGBB) 로 변환.  ui_draw_image* 가 요구하는
     * 형식.  변환 후엔 24bpp 는 더 이상 안 씀 — png_release 까지 arena 안에
     * 남아있을 뿐 (별도 free 불가). */
    UINTN n_px = (UINTN)w * (UINTN)h;
    UINT32 *rgba = (UINT32 *)png_arena_alloc(n_px * sizeof(UINT32));
    if (!rgba) { png_release(); return; }
    const UINT8 *src = (const UINT8 *)rgb24;
    for (UINTN i = 0; i < n_px; i++) {
        UINT32 R = src[3 * i + 0];
        UINT32 G = src[3 * i + 1];
        UINT32 B = src[3 * i + 2];
        rgba[i] = (R << 16) | (G << 8) | B;
    }

    /* tEXt Dimensions 빠진 경우 fallback. */
    if (!ss_cache.dim_text[0]) {
        UINT32 ii = 0;
        ii += itoa_u(w, ss_cache.dim_text + ii,
                     sizeof(ss_cache.dim_text) - ii);
        if (ii + 1 < sizeof(ss_cache.dim_text))
            ss_cache.dim_text[ii++] = 'x';
        ii += itoa_u(h, ss_cache.dim_text + ii,
                     sizeof(ss_cache.dim_text) - ii);
        ss_cache.dim_text[ii] = 0;
    }

    ss_cache.rgba = rgba;
    ss_cache.w = w;
    ss_cache.h = h;
    ss_cache.for_index = ss_state.selected;
    ss_cache.valid = TRUE;
}

static BOOLEAN list_has_focus(void) { return ss_state.focus == SS_FOCUS_LIST; }

static void focus_to_button(void)
{
    if (entry_count == 0 || ss_videos) return;          /* no View button in the video list */   /* 빈 디렉토리엔 View 버튼 자체가 없음 */
    ss_state.focus = SS_FOCUS_BUTTON;
    ss_state.dirty = TRUE;
}

static void focus_to_list(void)
{
    ss_state.focus = SS_FOCUS_LIST;
    ss_state.dirty = TRUE;
}

/* ================================================================== */
/* F_ile dropdown                                                      */
/* ================================================================== */

/* Forward decls — items[] 가 callbacks 를 참조. */
static void enter_fullscreen(void);
static void prompt_delete(void);

static BOOLEAN dd_gray_empty(void)
{
    return entry_count == 0;
}
static BOOLEAN dd_gray_view(void) { return entry_count == 0 || ss_videos; }   /* no video player */

static void dd_act_view(void)    { enter_fullscreen(); }
static void dd_act_delete(void)  { prompt_delete(); }

static const dd_item_t file_items[] = {
    { DD_ACTION, "View",   "Enter", dd_gray_view,  dd_act_view   },
    { DD_ACTION, "Delete", "Del",   dd_gray_empty, dd_act_delete },
};
#define FILE_ITEM_COUNT  (sizeof(file_items) / sizeof(file_items[0]))

/* 메뉴 박스 위치 — "F_ile" 라벨 시작 col 과 정렬 (메뉴바 row 0 의 col 1). */
#define DD_MAIN_X  1
#define DD_MAIN_Y  1

static UINT32 dd_strlen(const char *s)
{
    UINT32 n = 0;
    if (s) while (s[n]) n++;
    return n;
}

static UINT32 dd_menu_width(void)
{
    UINT32 max_label = 0, max_right = 0;
    for (UINT32 i = 0; i < FILE_ITEM_COUNT; i++) {
        const dd_item_t *it = &file_items[i];
        if (it->kind == DD_SEPARATOR) continue;
        UINT32 ll = dd_strlen(it->label);
        if (ll > max_label) max_label = ll;
        if (it->shortcut) {
            UINT32 rl = dd_strlen(it->shortcut);
            if (rl > max_right) max_right = rl;
        }
    }
    UINT32 inner = max_label;
    if (max_right > 0) inner += 2 + max_right;
    return inner + 4;   /* 좌우 padding 1 + 좌우 border 1 = 4 */
}

static UINT8 dd_first_selectable(void)
{
    for (UINT32 i = 0; i < FILE_ITEM_COUNT; i++) {
        const dd_item_t *it = &file_items[i];
        if (it->kind == DD_SEPARATOR) continue;
        if (it->is_grayed && it->is_grayed()) continue;
        return (UINT8)i;
    }
    return 0xFF;
}

static void dd_open(void)
{
    ss_state.dd_state = DD_OPEN;
    UINT8 first = dd_first_selectable();
    ss_state.dd_idx = (first == 0xFF) ? 0 : first;
    ss_state.dirty = TRUE;
}

static void dd_close(void)
{
    ss_state.dd_state = DD_CLOSED;
    ss_state.dirty = TRUE;
}

static BOOLEAN dd_is_open(void) { return ss_state.dd_state != DD_CLOSED; }

static void dd_move(INT32 delta)
{
    INT32 n = FILE_ITEM_COUNT;
    INT32 i = ss_state.dd_idx;
    while (1) {
        i += delta;
        if (i < 0 || i >= n) return;
        const dd_item_t *it = &file_items[i];
        if (it->kind == DD_SEPARATOR) continue;
        if (it->is_grayed && it->is_grayed()) continue;
        ss_state.dd_idx = (UINT8)i;
        ss_state.dirty = TRUE;
        return;
    }
}

static void dd_activate(void)
{
    const dd_item_t *it = &file_items[ss_state.dd_idx];
    if (it->kind != DD_ACTION) return;
    if (it->is_grayed && it->is_grayed()) return;
    dd_close();
    if (it->on_activate) it->on_activate();
}

static void dd_handle_key(UINT16 key)
{
    if (KBD_KEY_IS_E0(key)) {
        UINT8 sc = (UINT8)(key & 0xFF);
        switch (sc) {
        case 0x48: dd_move(-1); return;                       /* ↑ */
        case 0x50: dd_move(+1); return;                       /* ↓ */
        case 0x47:                                            /* Home */
            ss_state.dd_idx = 0;
            dd_move(0);
            {
                UINT8 f = dd_first_selectable();
                if (f != 0xFF) {
                    ss_state.dd_idx = f;
                    ss_state.dirty = TRUE;
                }
            }
            return;
        case 0x4F: {                                          /* End */
            INT32 i = FILE_ITEM_COUNT - 1;
            while (i >= 0) {
                const dd_item_t *it = &file_items[i];
                if (it->kind != DD_SEPARATOR &&
                    !(it->is_grayed && it->is_grayed())) {
                    ss_state.dd_idx = (UINT8)i;
                    ss_state.dirty = TRUE;
                    return;
                }
                i--;
            }
            return;
        }
        default: return;
        }
    }
    UINT8 sc = (UINT8)(key & 0xFF);
    if (sc == 0x01) { dd_close(); return; }                   /* Esc */
    if (sc == 0x1C) { dd_activate(); return; }                /* Enter */
}

/* ================================================================== */
/* Render — chrome                                                     */
/* ================================================================== */

static void draw_menubar(surface_t *s)
{
    layer3_topbar_begin(s);
    layer3_topbar_slot(s, 1, "F", "ile");
    layer3_topbar_title(s, ss_videos ? "Video Folder" : "Screenshot Gallery");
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
    layer3_botbar_begin(s);
    layer3_botbar_slot(s, 1,  "F1",    "Help");
    layer3_botbar_slot(s, 10, "F10",   "Menu");
    if (ss_videos) {
        layer3_botbar_slot(s, 20, "Del",   "Delete");
        layer3_botbar_slot(s, 32, "F5",    "Refresh");
    } else {
        layer3_botbar_slot(s, 20, "Enter", "View");
        layer3_botbar_slot(s, 32, "Del",   "Delete");
        layer3_botbar_slot(s, 44, "F5",    "Refresh");
    }
    layer3_botbar_esc_exit(s);
}

/* ================================================================== */
/* Render — slot list                                                  */
/* ================================================================== */

static void draw_slot_row(surface_t *s, UINT32 row,
                          UINT32 entry_index, BOOLEAN is_selected)
{
    const entry_t *e = &entries[entry_index];

    /* Dual-highlight (snapshot 패턴):
     *   active  (selected + focus=LIST)   : LIGHT_CYAN / BLACK
     *   passive (selected + focus=BUTTON) : LIGHT_GRAY / BLACK — 선택 기억
     *                                       유지하되 포커스는 버튼에 있음
     *   비선택                              : BLUE / WHITE */
    BOOLEAN active  = is_selected && list_has_focus();
    BOOLEAN passive = is_selected && !list_has_focus();
    UINT32 bg, fg_main, fg_dim;
    if (active) {
        bg = UI_PAL_SELECT_BG;
        fg_main = UI_PAL_SELECT_TEXT;
        fg_dim  = UI_PAL_SELECT_TEXT;
    } else if (passive) {
        bg = CGA_LIGHT_GRAY;
        fg_main = CGA_BLACK;
        fg_dim  = CGA_BLACK;
    } else {
        bg = UI_PAL_BODY_BG;
        fg_main = UI_PAL_BODY_TEXT;
        fg_dim  = UI_PAL_BODY_DIM;
    }

    ui_fill_rect(s, LIST_X_FIRST * UI_CELL_W, row * UI_CELL_H,
                 LIST_INNER_W * UI_CELL_W, UI_CELL_H, bg);

    UINT32 col = LIST_X;
    if (is_selected) {
        ui_draw_char(s, (col - 1) * UI_CELL_W, row * UI_CELL_H,
                     0x10, fg_main, bg);   /* ▶ */
    }

    /* 파일명. */
    ui_draw_string(s, col, row, e->name, fg_main, bg);

    /* 시각 — "MM-DD HH:MM" 우측 정렬 (suffix col + 우측 1-space 패딩). */
    char dt[16];
    format_short_dt(dt, sizeof(dt), e->dos_datetime);
    UINT32 dt_len = ui_strwidth_cells(dt);
    UINT32 dt_col = (LIST_X_LAST + 1) - dt_len - 1;   /* -1 = 우측 패딩 */
    ui_draw_string(s, dt_col, row, dt, fg_dim, bg);
}

static void draw_slot_list(surface_t *s)
{
    for (UINT32 i = 0; i < LIST_VIS_ROWS; i++) {
        UINT32 idx = ss_state.scroll_top + i;
        UINT32 row = LIST_ROW_FIRST + i;
        if (idx >= entry_count) {
            ui_fill_rect(s, LIST_X_FIRST * UI_CELL_W, row * UI_CELL_H,
                         LIST_INNER_W * UI_CELL_W, UI_CELL_H,
                         UI_PAL_BODY_BG);
            continue;
        }
        BOOLEAN sel = (idx == ss_state.selected);
        draw_slot_row(s, row, idx, sel);
    }

    /* 빈 상태 — 박스 가운데 dim 안내. */
    if (entry_count == 0) {
        const char *msg = "(no screenshots)";
        UINT32 mlen = ui_strwidth_cells(msg);
        UINT32 mid_col = LIST_BOX_COL + (LIST_BOX_W - mlen) / 2;
        UINT32 mid_row = LIST_BOX_ROW + LIST_BOX_H / 2;
        ui_draw_string(s, mid_col, mid_row, msg,
                       UI_PAL_BODY_DIM, UI_PAL_BODY_BG);
    }

    /* 우상단 카운터 (스크롤 가능할 때만, snapshot 패턴 동일). */
    if (entry_count > LIST_VIS_ROWS) {
        char buf[16];
        UINT32 i = 0;
        i += itoa_u(ss_state.selected + 1, buf + i, sizeof(buf) - i);
        if (i + 3 < sizeof(buf)) {
            buf[i++] = ' '; buf[i++] = '/'; buf[i++] = ' ';
        }
        i += itoa_u(entry_count, buf + i, sizeof(buf) - i);
        buf[i] = 0;

        UINT32 blen = ui_strwidth_cells(buf);
        UINT32 cx   = LIST_X_LAST - blen + 1;
        UINT32 cy   = LIST_BOX_ROW;
        ui_draw_string(s, cx, cy, buf, CGA_LIGHT_CYAN, UI_PAL_BODY_BG);
    }
}

/* ================================================================== */
/* Render — meta panel                                                 */
/* ================================================================== */

/* 우측 영역 (캔버스 위, 박스 밖) 에 라벨/값 한 줄.  배경 = GUI 캔버스.
 * 라벨 / 콜론 / 값 모두 GUI_TEXT (흰색).  py 는 픽셀 좌표 — cell 격자 외
 * 미감 보정용. */
static void draw_meta_line(surface_t *s, UINT32 py,
                           const char *label, const char *value)
{
    ui_draw_string_px(s, META_X_PX, py, label,
                      UI_PAL_GUI_TEXT, UI_PAL_GUI_BG);
    ui_draw_string_px(s, META_X_PX + META_COLON_DX, py, ": ",
                      UI_PAL_GUI_TEXT, UI_PAL_GUI_BG);
    ui_draw_string_px(s, META_X_PX + META_VALUE_DX, py, value,
                      UI_PAL_GUI_TEXT, UI_PAL_GUI_BG);
}

static void draw_thumb(surface_t *s)
{
    /* CGA_BLACK 배경 — 사진 letterbox 의 contrast 살림.  src=NULL 이면
     * (선택 없음 / 디코드 실패) 박스만 깜깜하게.  src 종횡비가 박스와
     * 다르면 ui_draw_image_letterbox 가 nearest-neighbor scale 후 양쪽/
     * 위아래에 검은 여백 두고 가운데 정렬 (잡아늘림 X). */
    ui_draw_image_letterbox(s, THUMB_X_PX, THUMB_Y_PX,
                            THUMB_W_PX, THUMB_H_PX,
                            ss_cache.valid ? ss_cache.rgba : NULL,
                            ss_cache.valid ? ss_cache.w : 0,
                            ss_cache.valid ? ss_cache.h : 0,
                            CGA_BLACK);
}

/* TV 풍 버튼 — snapshot 패턴 미러.  accent_idx = 핫키 글자 위치 (0-based,
 * 255 면 accent 없음).  focused = 키보드 포커스 받았는지 (focus 추적 미구현
 * — 일단 normal 상태만, 색 매크로만 후속 준비).  is_default → 양옆 chevron. */
static void draw_button(surface_t *s, UINT32 col, UINT32 w, const char *text,
                        UINT8 accent_idx, BOOLEAN focused, BOOLEAN is_default)
{
    UINT32 bg        = focused ? UI_PAL_BUTTON_FOCUS_BG
                                : UI_PAL_BUTTON_BG;
    UINT32 text_fg   = focused ? UI_PAL_BUTTON_FOCUS_TEXT
                                : UI_PAL_BUTTON_TEXT;
    UINT32 accent_fg = focused ? UI_PAL_BUTTON_FOCUS_HOTKEY
                                : UI_PAL_BUTTON_HOTKEY;

    ui_fill_rect(s, col * UI_CELL_W, BTN_ROW * UI_CELL_H,
                 w * UI_CELL_W, UI_CELL_H, bg);

    UINT32 tlen = ui_strwidth_cells(text);
    UINT32 tcol = col + (w - tlen) / 2;
    for (UINT32 i = 0; i < tlen; i++) {
        UINT32 fg = (i == accent_idx) ? accent_fg : text_fg;
        ui_draw_char(s, (tcol + i) * UI_CELL_W, BTN_ROW * UI_CELL_H,
                     (UINT8)text[i], fg, bg);
    }

    /* TV 그림자 — 우측 1 cell + 하단 1 cell, CP437 half-block 으로 셀 내
     * 절반만 dark. */
    ui_draw_char(s, (col + w) * UI_CELL_W, BTN_ROW * UI_CELL_H,
                 0xDC, UI_PAL_BUTTON_SHADOW, UI_PAL_GUI_BG);
    for (UINT32 i = 1; i <= w; i++) {
        ui_draw_char(s, (col + i) * UI_CELL_W, BTN_SHADOW_ROW * UI_CELL_H,
                     0xDF, UI_PAL_BUTTON_SHADOW, UI_PAL_GUI_BG);
    }

    if (is_default) {
        if (col >= 1) {
            ui_draw_char(s, (col - 1) * UI_CELL_W, BTN_ROW * UI_CELL_H,
                         0x10, CGA_BLACK, UI_PAL_GUI_BG);  /* ► */
        }
        ui_draw_char(s, (col + w + 1) * UI_CELL_W, BTN_ROW * UI_CELL_H,
                     0x11, CGA_BLACK, UI_PAL_GUI_BG);     /* ◄ */
    }
}

static void dd_draw(surface_t *s)
{
    if (!dd_is_open()) return;

    UINT32 w = dd_menu_width();
    UINT32 h = FILE_ITEM_COUNT + 2;   /* + 상하 border */
    UINT32 box_x = DD_MAIN_X;
    UINT32 box_y = DD_MAIN_Y;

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
        ui_draw_char(s, (box_x + c) * UI_CELL_W, py_t, 0xCD,
                     UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
        ui_draw_char(s, (box_x + c) * UI_CELL_W, py_b, 0xCD,
                     UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    }
    for (UINT32 r = 1; r < h - 1; r++) {
        ui_draw_char(s, px_l, (box_y + r) * UI_CELL_H, 0xBA,
                     UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
        ui_draw_char(s, px_r, (box_y + r) * UI_CELL_H, 0xBA,
                     UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    }

    /* 항목들 */
    for (UINT32 i = 0; i < FILE_ITEM_COUNT; i++) {
        const dd_item_t *it = &file_items[i];
        UINT32 row = box_y + 1 + i;

        if (it->kind == DD_SEPARATOR) {
            ui_draw_char(s, px_l, row * UI_CELL_H, 0xCC,
                         UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
            ui_draw_char(s, px_r, row * UI_CELL_H, 0xB9,
                         UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
            for (UINT32 c = 1; c < w - 1; c++) {
                ui_draw_char(s, (box_x + c) * UI_CELL_W, row * UI_CELL_H,
                             0xCD, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
            }
            continue;
        }

        BOOLEAN grayed   = (it->is_grayed && it->is_grayed());
        BOOLEAN selected = (i == ss_state.dd_idx);
        UINT32 bg = (selected && !grayed) ? UI_PAL_SELECT_BG : UI_PAL_BODY_BG;
        UINT32 fg;
        if (selected && !grayed) fg = UI_PAL_SELECT_TEXT;
        else if (grayed)         fg = CGA_DARK_GRAY;
        else                     fg = UI_PAL_BODY_TEXT;

        ui_fill_rect(s, (box_x + 1) * UI_CELL_W, row * UI_CELL_H,
                     (w - 2) * UI_CELL_W, UI_CELL_H, bg);

        ui_draw_string(s, box_x + 2, row, it->label, fg, bg);

        if (it->shortcut) {
            UINT32 sl = dd_strlen(it->shortcut);
            ui_draw_string(s, box_x + w - 2 - sl, row, it->shortcut, fg, bg);
        }
    }
}

static void draw_view_button(surface_t *s)
{
    UINT32 col = BTN_RIGHT_COL - VIEW_BTN_W + 1;   /* 70 */
    BOOLEAN focused = (ss_state.focus == SS_FOCUS_BUTTON);
    /* "View" 의 V 가 accent (시각 anchor) — 'V' 키 wire 는 미구현, 현재는
     * Enter 만 진입.  default 표식 (chevron) 으로 "Enter 가 디폴트" 안내. */
    draw_button(s, col, VIEW_BTN_W, "View", 0, focused, TRUE);
}

static void draw_meta_panel(surface_t *s)
{
    if (entry_count == 0) return;

    const entry_t *e = &entries[ss_state.selected];

    char size_buf[16], dt_buf[24];
    format_size(e->size, size_buf, sizeof(size_buf));
    format_full_dt(dt_buf, sizeof(dt_buf), e->dos_datetime);

    if (ss_videos) {
        UINT32 py = THUMB_Y_PX + UI_CELL_H;
        draw_meta_line(s, py, "Date", dt_buf);                                  py += META_VSTEP;
        draw_meta_line(s, py, "Length", ss_cache.len_text[0] ? ss_cache.len_text : "-");  py += META_VSTEP;
        draw_meta_line(s, py, "Dim", ss_cache.dim_text[0] ? ss_cache.dim_text : "-");     py += META_VSTEP;
        draw_meta_line(s, py, "Format", ss_cache.fmt_text[0] ? ss_cache.fmt_text : "-");  py += META_VSTEP;
        draw_meta_line(s, py, "Size", size_buf);                                py += 2 * META_VSTEP;
        if (vidcap_file_in_use(e->name))
            ui_draw_string_px(s, META_X_PX, py, "Being recorded now.", UI_PAL_GUI_TEXT, UI_PAL_GUI_BG);
        else
            ui_draw_string_px(s, META_X_PX, py, "Play it from the machine folder.", UI_PAL_GUI_TEXT, UI_PAL_GUI_BG);
        return;
    }
    /* 순서: Date → Dim → Size (스냅샷 패턴 — 사이즈가 제일 마지막). */
    UINT32 py = META_Y_PX;
    draw_meta_line(s, py, "Date", dt_buf);             py += META_VSTEP;
    draw_meta_line(s, py, "Dim",
                   ss_cache.valid ? ss_cache.dim_text : "(...)");
    py += META_VSTEP;
    draw_meta_line(s, py, "Size", size_buf);
}

/* ================================================================== */
/* Render — fullscreen view                                            */
/* ================================================================== */

/* 1:1 모드의 viewport 좌표를 src/콘텐츠 영역 폭에 맞춰 clamp.  매 그리기
 * 직전 호출 — 화살표 키와 ss_cache.w/h 변화 모두 흡수. */
static void clamp_viewport(void)
{
    if (!ss_cache.valid) { ss_state.vx = ss_state.vy = 0; return; }

    INT32 max_x = (INT32)ss_cache.w - (INT32)FULL_W;
    INT32 max_y = (INT32)ss_cache.h - (INT32)FULL_H;
    if (max_x < 0) max_x = 0;
    if (max_y < 0) max_y = 0;
    if (ss_state.vx < 0)       ss_state.vx = 0;
    if (ss_state.vx > max_x)   ss_state.vx = max_x;
    if (ss_state.vy < 0)       ss_state.vy = 0;
    if (ss_state.vy > max_y)   ss_state.vy = max_y;
}

static void draw_fullscreen_menubar(surface_t *s)
{
    /* 풀스크린엔 메뉴 없음 — 좌상단 슬롯 비움 (그리드 모드의 F_ile 라벨이
     * 풀스크린엔 동작 안 함, 거짓 광고 회피).  우측 타이틀만 유지. */
    layer3_topbar_begin(s);
    char title[40];
    UINT32 i = 0;
    if (entry_count > 0) {
        const char *n = entries[ss_state.selected].name;
        while (n[i] && i + 1 < sizeof(title) - 8) { title[i] = n[i]; i++; }
    }
    title[i++] = ' ';
    title[i++] = '(';
    if (ss_state.view == SS_VIEW_FULL_FIT) {
        title[i++] = 'f'; title[i++] = 'i'; title[i++] = 't';
    } else {
        title[i++] = '1'; title[i++] = ':'; title[i++] = '1';
    }
    title[i++] = ')';
    title[i]   = 0;
    layer3_topbar_title(s, title);
}

static void draw_fullscreen_botbar(surface_t *s)
{
    layer3_botbar_begin(s);
    if (ss_state.view == SS_VIEW_FULL_FIT) {
        layer3_botbar_slot(s, 1,  "F",      "1:1");
        layer3_botbar_slot(s, 8,  "Arrows", "Prev/Next");
        layer3_botbar_slot(s, 25, "Esc",    "Back");
    } else {
        layer3_botbar_slot(s, 1,  "F",      "Fit");
        layer3_botbar_slot(s, 8,  "Arrows", "Scroll");
        layer3_botbar_slot(s, 22, "Esc",    "Back");
    }
    layer3_botbar_esc_exit(s);
}

static void draw_fullscreen(surface_t *s)
{
    surface_clear(s, UI_PAL_GUI_BG);
    draw_fullscreen_menubar(s);

    /* 콘텐츠 영역 — rows 1..23. */
    if (ss_state.view == SS_VIEW_FULL_FIT) {
        ui_draw_image_letterbox(s, FULL_X, FULL_Y, FULL_W, FULL_H,
                                ss_cache.valid ? ss_cache.rgba : NULL,
                                ss_cache.valid ? ss_cache.w : 0,
                                ss_cache.valid ? ss_cache.h : 0,
                                UI_PAL_GUI_BG);
    } else {
        /* 1:1 — 콘텐츠 영역 GUI_BG 채운 뒤 src ROI 직접 blit. */
        ui_fill_rect(s, FULL_X, FULL_Y, FULL_W, FULL_H, UI_PAL_GUI_BG);
        if (ss_cache.valid) {
            clamp_viewport();
            UINT32 roi_w = FULL_W;
            UINT32 roi_h = FULL_H;
            INT32  off_x = 0, off_y = 0;
            /* 작은 캡처 — 가운데 박힘. */
            if (ss_cache.w < FULL_W) {
                off_x = ((INT32)FULL_W - (INT32)ss_cache.w) / 2;
                roi_w = ss_cache.w;
            }
            if (ss_cache.h < FULL_H) {
                off_y = ((INT32)FULL_H - (INT32)ss_cache.h) / 2;
                roi_h = ss_cache.h;
            }
            ui_draw_image_roi(s, FULL_X + off_x, FULL_Y + off_y,
                              ss_cache.rgba, ss_cache.w, ss_cache.h,
                              (UINT32)ss_state.vx, (UINT32)ss_state.vy,
                              roi_w, roi_h);
        }
    }

    draw_fullscreen_botbar(s);
}

/* ================================================================== */
/* Render — top                                                        */
/* ================================================================== */

static void render(void)
{
    surface_t *s = &hypervisor_surface;
    if (!s->pixels) return;

    /* 디코드는 모든 모드에서 항상 살아있어야 — 그리드의 썸네일 + 메타,
     * 풀스크린의 이미지 모두 같은 캐시를 본다. */
    ensure_cache();

    if (ss_state.view == SS_VIEW_GRID) {
        surface_clear(s, UI_PAL_GUI_BG);
        draw_menubar(s);
        draw_outer_canvas(s);
        draw_list_panel_frame(s);
        draw_slot_list(s);
        /* 선택 대상 없을 땐 우측 영역 비워둠 (snapshot 패턴 — 빈 슬롯에선
         * 썸네일/메타/버튼 자체가 안 뜸). */
        if (entry_count > 0) {
            if (!ss_videos) draw_thumb(s);
            draw_meta_panel(s);
            if (!ss_videos) draw_view_button(s);
        }
        draw_hotkey_strip(s);
        /* Dropdown 은 본문 위에 마지막으로 — 메뉴바 바로 아래로 떨어짐. */
        dd_draw(s);
    } else {
        draw_fullscreen(s);
    }

    s->used.x = 0;
    s->used.y = 0;
    s->used.w = UI_COLS * UI_CELL_W;
    s->used.h = UI_ROWS * UI_CELL_H;
    s->dirty  = s->used;
}

/* ================================================================== */
/* Key handling                                                        */
/* ================================================================== */

static void move_selected(INT32 delta)
{
    if (entry_count == 0) return;
    INT32 new_sel = (INT32)ss_state.selected + delta;
    if (new_sel < 0) new_sel = 0;
    if ((UINT32)new_sel >= entry_count) new_sel = (INT32)entry_count - 1;
    if ((UINT32)new_sel != ss_state.selected) {
        ss_state.selected = (UINT32)new_sel;
        clamp_state();
        ss_state.dirty = TRUE;
    }
}

/* F1 — General Help.  Layer 3 5종 General Help 와 같은 컨셉-중심 톤:
 * 캡처가 이 앱 밖에서 발생한다는 사실 + fit/1:1 두 모드 + 두 모드의 ←→
 * 의미가 달라지는 규칙에 집중.  키 목록은 보텀바와 F_ile 드롭다운
 * shortcut 표시가 책임. */
static void show_help(void)
{
    static const char *const help_lines[] = {
        "",
        "Screenshot Gallery shows PNG captures saved",
        "to disk during this session.",
        "",
        "To take a new screenshot, use the Screen",
        "Capture entry in the menu, or assign a",
        "hotkey under Setup > Hotkey Bindings.",
        "",
        "Enter opens a screenshot in full-screen view.",
        "Press F there to toggle between fit-to-screen",
        "and 1:1 pixel mode.  In fit mode, left and",
        "right arrows step through files; in 1:1 mode",
        "they pan the viewport.",
        "",
        "Del removes the selected file permanently.",
        "F5 rescans the folder for new captures.",
    };
    ui_modal_info_lines("General Help", help_lines,
                        sizeof(help_lines) / sizeof(help_lines[0]),
                        UI_MODAL_LINES_LEFT);
    ss_state.dirty = TRUE;
}

/* Del 모달 — 현재 선택 entry 의 삭제 확인. */
static void prompt_delete(void)
{
    if (entry_count == 0) return;
    const entry_t *e = &entries[ss_state.selected];
    if (ss_videos && vidcap_file_in_use(e->name)) {
        ui_toast_show("Being recorded - stop the recording first.");
        return;
    }

    /* "Delete SHOT042.PNG?  This cannot be undone." — design doc 문구. */
    char body[72];
    UINT32 i = 0;
    const char *p1 = "Delete ";
    while (p1[i] && i + 1 < sizeof(body)) { body[i] = p1[i]; i++; }
    UINT32 j = 0;
    while (e->name[j] && i + 1 < sizeof(body)) { body[i++] = e->name[j++]; }
    const char *p2 = "?  This cannot be undone.";
    UINT32 k = 0;
    while (p2[k] && i + 1 < sizeof(body)) { body[i++] = p2[k++]; }
    body[i] = 0;

    /* pending state 기록 — index 와 name 둘 다.  사용자가 모달 떠있는
     * 동안 selection 을 움직일 수는 없지만 (입력 흡수됨), 안전하게 둘 다
     * 기억. */
    ss_state.pending_op = SS_PENDING_DELETE;
    ss_state.pending_index = ss_state.selected;
    str_copy(ss_state.pending_name, sizeof(ss_state.pending_name), e->name);

    ui_modal_confirm(ss_videos ? "Videos" : "Screenshots", body);
}

/* Modal confirm 후 실제 삭제. */
static void do_delete(void)
{
    if (entry_count == 0) return;

    char path[40];
    path_for(path, sizeof(path), ss_state.pending_name);

    EFI_STATUS st = meta_unlink(path);
    if (EFI_ERROR(st)) {
        ui_toast_show(ss_videos ? "Couldn't delete the video." : "Couldn't delete screenshot.");
        return;
    }

    /* 캐시 invalidate + 디렉토리 re-enumerate.  selected 는 같은 위치에서
     * 다음 entry 자동 적층 (clamp_state 가 새 entry_count 에 맞춤). */
    invalidate_cache();
    enumerate();
    clamp_state();
    ss_state.dirty = TRUE;
}

static void consume_pending_op(void)
{
    if (ss_state.pending_op == SS_PENDING_NONE) return;
    if (ui_modal_is_visible()) return;

    ss_pending_op_t op = ss_state.pending_op;
    ss_state.pending_op = SS_PENDING_NONE;

    if (ui_modal_was_cancelled()) {
        ss_state.dirty = TRUE;   /* 모달 흔적 redraw */
        return;
    }

    switch (op) {
    case SS_PENDING_DELETE:
        do_delete();
        break;
    default:
        break;
    }
}

/* Enter 풀스크린 모드.  현재 선택을 미리 디코드 — 실패면 토스트로 알리고
 * 그리드 그대로 머묾.  진입 시 자동 모드: 캡처가 FULL_W × FULL_H 안에
 * 들어가면 1:1, 더 크면 fit. */
static void enter_fullscreen(void)
{
    if (entry_count == 0 || ss_videos) return;          /* no video player (DESIGN-VIDEO-CAPTURE §8) */
    ensure_cache();
    if (!ss_cache.valid) {
        ui_toast_show("Couldn't decode image.");
        return;
    }
    if (ss_cache.w <= FULL_W && ss_cache.h <= FULL_H) {
        ss_state.view = SS_VIEW_FULL_11;
        ss_state.vx = 0;
        ss_state.vy = 0;
    } else {
        ss_state.view = SS_VIEW_FULL_FIT;
    }
    ss_state.dirty = TRUE;
}

/* 풀스크린 fit 모드 ↔ 1:1 모드 토글.  1:1 → fit 시 viewport 잊음;
 * fit → 1:1 시 viewport 중앙으로 초기화. */
static void toggle_fit_11(void)
{
    if (ss_state.view == SS_VIEW_FULL_FIT) {
        ss_state.view = SS_VIEW_FULL_11;
        if (ss_cache.valid) {
            ss_state.vx = (INT32)ss_cache.w / 2 - (INT32)FULL_W / 2;
            ss_state.vy = (INT32)ss_cache.h / 2 - (INT32)FULL_H / 2;
            clamp_viewport();
        }
    } else if (ss_state.view == SS_VIEW_FULL_11) {
        ss_state.view = SS_VIEW_FULL_FIT;
    }
    ss_state.dirty = TRUE;
}

/* 1:1 viewport 스크롤 step — 1 cell (16 px) 가 자연 단위. */
#define VP_STEP        UI_CELL_H

static void handle_key_grid(UINT16 key)
{
    UINT8 sc = (UINT8)(key & 0xFF);

    /* Dropdown 가시 시 모든 입력 흡수 — dd 자체가 Esc/Enter/↑↓/Home/End 등
     * 처리. */
    if (dd_is_open()) {
        dd_handle_key(key);
        return;
    }

    if (KBD_KEY_IS_E0(key)) {
        switch (sc) {
        case 0x48:                                       /* ↑ */
            /* BUTTON 에서 ↑ = LIST 로 복귀 (snapshot 패턴).  LIST 에선
             * 위 슬롯으로 네비. */
            if (ss_state.focus == SS_FOCUS_BUTTON) focus_to_list();
            else move_selected(-1);
            return;
        case 0x50:                                       /* ↓ */
            /* BUTTON 아래엔 항목 없음 → noop.  LIST 는 아래 슬롯으로. */
            if (ss_state.focus == SS_FOCUS_BUTTON) return;
            move_selected(+1);
            return;
        case 0x4D:                                       /* → */
            /* LIST → BUTTON 으로 포커스 이동.  BUTTON 에선 우측 버튼이 더
             * 없으므로 noop (View 단일). */
            if (ss_state.focus == SS_FOCUS_LIST) focus_to_button();
            return;
        case 0x4B:                                       /* ← */
            /* BUTTON → LIST 복귀.  LIST 에선 noop (좌측 영역 더 없음). */
            if (ss_state.focus == SS_FOCUS_BUTTON) focus_to_list();
            return;
        case 0x49: move_selected(-(INT32)LIST_VIS_ROWS); return; /* PgUp */
        case 0x51: move_selected(+(INT32)LIST_VIS_ROWS); return; /* PgDn */
        case 0x47:                                       /* Home */
            ss_state.selected = 0;
            clamp_state();
            ss_state.dirty = TRUE;
            return;
        case 0x4F:                                       /* End */
            if (entry_count > 0) {
                ss_state.selected = entry_count - 1;
                clamp_state();
                ss_state.dirty = TRUE;
            }
            return;
        case 0x53:                                       /* Del (extended) */
            prompt_delete();
            return;
        default: break;
        }
    } else {
        switch (sc) {
        case 0x3B:                                       /* F1 — General Help */
            show_help();
            return;
        case 0x1C:                                       /* Enter — 풀스크린 */
        case 0x2F:                                       /* V — 동일 (View 버튼 accent) */
            /* focus 위치 무관 — View 가 default 액션 (단일 버튼). */
            enter_fullscreen();
            return;
        case 0x0F:                                       /* Tab — 영역 순환 */
            if (ss_state.focus == SS_FOCUS_LIST) focus_to_button();
            else                                  focus_to_list();
            return;
        case 0x3F:                                       /* F5 — Refresh */
            enumerate();
            invalidate_cache();
            clamp_state();
            ss_state.dirty = TRUE;
            return;
        case 0x44:                                       /* F10 — F_ile menu */
            dd_open();
            return;
        default: break;
        }
    }
}

static void handle_key_fullscreen(UINT16 key)
{
    UINT8 sc = (UINT8)(key & 0xFF);

    /* `F` — fit/1:1 토글.  scan code 0x21. */
    if (!KBD_KEY_IS_E0(key) && sc == 0x21) {
        toggle_fit_11();
        return;
    }

    if (ss_state.view == SS_VIEW_FULL_FIT) {
        /* 파일 네비. */
        if (KBD_KEY_IS_E0(key)) {
            switch (sc) {
            case 0x4B:                                   /* ← */
            case 0x49:                                   /* PgUp */
                move_selected(-1);
                /* 캐시 invalidate 는 ensure_cache 가 알아서 (for_index 다름). */
                return;
            case 0x4D:                                   /* → */
            case 0x51:                                   /* PgDn */
                move_selected(+1);
                return;
            case 0x47:                                   /* Home */
                ss_state.selected = 0;
                clamp_state();
                ss_state.dirty = TRUE;
                return;
            case 0x4F:                                   /* End */
                if (entry_count > 0) {
                    ss_state.selected = entry_count - 1;
                    clamp_state();
                    ss_state.dirty = TRUE;
                }
                return;
            default: break;
            }
        }
    } else {
        /* SS_VIEW_FULL_11 — viewport 스크롤. */
        if (KBD_KEY_IS_E0(key)) {
            switch (sc) {
            case 0x4B: ss_state.vx -= VP_STEP; ss_state.dirty = TRUE; return; /* ← */
            case 0x4D: ss_state.vx += VP_STEP; ss_state.dirty = TRUE; return; /* → */
            case 0x48: ss_state.vy -= VP_STEP; ss_state.dirty = TRUE; return; /* ↑ */
            case 0x50: ss_state.vy += VP_STEP; ss_state.dirty = TRUE; return; /* ↓ */
            case 0x49:                                   /* PgUp — 한 페이지 위 */
                ss_state.vy -= FULL_H;
                ss_state.dirty = TRUE;
                return;
            case 0x51:                                   /* PgDn */
                ss_state.vy += FULL_H;
                ss_state.dirty = TRUE;
                return;
            case 0x47:                                   /* Home — 좌상 끝 */
                ss_state.vx = 0;
                ss_state.vy = 0;
                ss_state.dirty = TRUE;
                return;
            case 0x4F:                                   /* End — 우하 끝 */
                if (ss_cache.valid) {
                    ss_state.vx = (INT32)ss_cache.w;
                    ss_state.vy = (INT32)ss_cache.h;
                    /* clamp_viewport 가 max 로 깎음. */
                    ss_state.dirty = TRUE;
                }
                return;
            default: break;
            }
        }
    }
}

void ui_screenshot_handle_key(UINT16 key, BOOLEAN down)
{
    if (!down) return;
    if (ss_state.view == SS_VIEW_GRID) handle_key_grid(key);
    else                                handle_key_fullscreen(key);
}

/* ================================================================== */
/* Public entry                                                        */
/* ================================================================== */

void ui_screenshot_enter(void)
{
    ss_state.exit_request = UI_SCREENSHOT_EXIT_NONE;
    ss_state.selected     = 0;
    ss_state.scroll_top   = 0;
    ss_state.view         = SS_VIEW_GRID;
    ss_state.focus        = SS_FOCUS_LIST;
    ss_state.vx = ss_state.vy = 0;
    ss_state.pending_op   = SS_PENDING_NONE;
    ss_state.dd_state     = DD_CLOSED;
    ss_state.drag_active  = FALSE;
    invalidate_cache();
    enumerate();
    clamp_state();
    /* 동기 렌더 — hostlog/snapshot enter 와 같은 패턴.  미루면 첫 프레임
     * 동안 LAYER_HYPERVISOR_ONLY 가 stale 픽셀을 풀스크린으로 늘려 화면이
     * 한 프레임 깨진다. */
    render();
    ss_state.dirty = FALSE;
    serial_printf("[ui-screenshot] enter — %u %a\n",
                  (UINT64)entry_count, (UINT64)(UINTN)(ss_videos ? "videos" : "screenshots"));
}

void ui_screenshot_leave(void)
{
    invalidate_cache();
    serial_print("[ui-screenshot] leave\n");
}

BOOLEAN ui_screenshot_handle_escape(void)
{
    /* Dropdown 열려있으면 닫기 — ui_tick 가 Esc 잡아서 여기로 들어오기 전에
     * dd_handle_key 안에서 처리되지만, 마우스 우클릭 경로도 같이 잡기 위해
     * 안전하게 분기. */
    if (dd_is_open()) {
        dd_close();
        return TRUE;
    }
    /* 풀스크린 모드 → 그리드로 한 단계 pop.  그리드면 FALSE → SETUP 으로. */
    if (ss_state.view != SS_VIEW_GRID) {
        ss_state.view = SS_VIEW_GRID;
        ss_state.dirty = TRUE;
        return TRUE;
    }
    return FALSE;
}

void ui_screenshot_tick(void)
{
    /* 모달 dismiss 직후 pending 액션 실행. */
    consume_pending_op();

    if (ss_state.dirty) {
        render();
        ss_state.dirty = FALSE;
    }
}

ui_screenshot_exit_t ui_screenshot_consume_exit_request(void)
{
    ui_screenshot_exit_t r = ss_state.exit_request;
    ss_state.exit_request = UI_SCREENSHOT_EXIT_NONE;
    return r;
}

/* ================================================================== */
/* Mouse — hit-test + handlers                                         */
/* ================================================================== */

/* 메뉴바 "F_ile" 라벨 hit-test (row 0, cols 1..4). */
static BOOLEAN hit_test_menubar_file(INT32 px, INT32 py)
{
    INT32 row = py / (INT32)UI_CELL_H;
    INT32 col = px / (INT32)UI_CELL_W;
    return row == 0 && col >= 1 && col <= 4;
}

/* Dropdown 항목 hit-test.  -1 = 박스 밖. */
static INT32 hit_test_dropdown(INT32 px, INT32 py)
{
    if (!dd_is_open()) return -1;
    INT32 row = py / (INT32)UI_CELL_H;
    INT32 col = px / (INT32)UI_CELL_W;
    UINT32 w  = dd_menu_width();
    UINT32 h  = FILE_ITEM_COUNT + 2;
    if (col < (INT32)DD_MAIN_X || col >= (INT32)(DD_MAIN_X + w)) return -1;
    if (row < (INT32)DD_MAIN_Y || row >= (INT32)(DD_MAIN_Y + h)) return -1;
    INT32 idx = row - (INT32)DD_MAIN_Y - 1;
    if (idx < 0 || idx >= (INT32)FILE_ITEM_COUNT) return -1;
    return idx;
}

static INT32 hit_test_list_row(INT32 px, INT32 py)
{
    INT32 x_min = (INT32)(LIST_X_FIRST * UI_CELL_W);
    INT32 x_max = (INT32)((LIST_X_LAST + 1) * UI_CELL_W);
    if (px < x_min || px >= x_max) return -1;

    INT32 y_min = (INT32)(LIST_ROW_FIRST * UI_CELL_H);
    INT32 y_max = (INT32)((LIST_ROW_LAST + 1) * UI_CELL_H);
    if (py < y_min || py >= y_max) return -1;

    UINT32 row = (UINT32)((py - y_min) / (INT32)UI_CELL_H);
    UINT32 idx = ss_state.scroll_top + row;
    if (idx >= entry_count) return -1;
    return (INT32)idx;
}

static BOOLEAN hit_test_view_button(INT32 px, INT32 py)
{
    if (entry_count == 0) return FALSE;
    INT32 y_min = (INT32)(BTN_ROW * UI_CELL_H);
    INT32 y_max = (INT32)((BTN_ROW + 1) * UI_CELL_H);
    if (py < y_min || py >= y_max) return FALSE;
    UINT32 col   = BTN_RIGHT_COL - VIEW_BTN_W + 1;
    INT32  x_min = (INT32)(col * UI_CELL_W);
    INT32  x_max = (INT32)((col + VIEW_BTN_W) * UI_CELL_W);
    return (px >= x_min && px < x_max);
}

/* 더블클릭 검출 — 같은 슬롯 위 두 번째 좌클릭이 임계 시간 이내면 View 발동
 * (snapshot 의 더블-클릭 = on_enter 패턴 미러, ACDSee 정통). */
#define DOUBLE_CLICK_US      500000ULL
static UINT64  last_click_tsc;
static UINT32  last_click_index;
static BOOLEAN last_click_valid;

void ui_screenshot_handle_hover(INT32 px, INT32 py)
{
    /* Dropdown 열려있으면 hover 가 항목 highlight 이동 (drag 로직 앞에). */
    if (dd_is_open()) {
        INT32 idx = hit_test_dropdown(px, py);
        if (idx >= 0 && ss_state.dd_idx != (UINT8)idx) {
            ss_state.dd_idx = (UINT8)idx;
            ss_state.dirty = TRUE;
        }
        return;
    }

    /* 1:1 모드 drag — left button 이 release 됐는지 polling 으로 검출 (down
     * 이벤트는 handle_click 이 받지만 up 은 ui.c 의 라우터가 흡수).  Held
     * 인 동안 cursor delta 만큼 viewport 이동 — Photoshop hand tool 패턴
     * (cursor 가 콘텐츠를 잡고 끄는 방향). */
    if (ss_state.drag_active) {
        if (!input_router_button_held(0)) {
            ss_state.drag_active = FALSE;
        } else if (ss_state.view == SS_VIEW_FULL_11) {
            INT32 dx = px - ss_state.drag_last_cx;
            INT32 dy = py - ss_state.drag_last_cy;
            ss_state.vx -= dx;
            ss_state.vy -= dy;
            ss_state.drag_last_cx = px;
            ss_state.drag_last_cy = py;
            ss_state.dirty = TRUE;
            return;
        } else {
            /* 풀스크린 외 모드로 빠졌으면 drag 폐기. */
            ss_state.drag_active = FALSE;
        }
    }

    /* snapshot 패턴 — 슬롯 hover-follow 폐기.  마우스로 슬롯 N 선택 후
     * 버튼 향해 이동 시 다른 슬롯이 의도 없이 선택되는 문제 회피.  선택은
     * 클릭/키보드 전용. */
    (void)px;
    (void)py;
}

BOOLEAN ui_screenshot_handle_click(INT32 px, INT32 py, UINT8 button)
{
    /* Dropdown 활성 — 우클릭 = 닫기, 좌클릭 = hit-test. */
    if (dd_is_open()) {
        if (button == 1) {
            dd_close();
            return TRUE;
        }
        if (button == 0) {
            INT32 idx = hit_test_dropdown(px, py);
            if (idx < 0) {
                /* 박스 밖 좌클릭 — 메뉴바 라벨 위면 toggle, 그 외는 close. */
                dd_close();
                return TRUE;
            }
            const dd_item_t *it = &file_items[idx];
            if (it->kind == DD_SEPARATOR) return TRUE;
            if (it->is_grayed && it->is_grayed()) return TRUE;
            ss_state.dd_idx = (UINT8)idx;
            dd_activate();
            return TRUE;
        }
        return TRUE;
    }

    /* 풀스크린 모드 — 우클릭 = 그리드 복귀. */
    if (ss_state.view != SS_VIEW_GRID) {
        if (button == 1) {
            ss_state.view = SS_VIEW_GRID;
            ss_state.dirty = TRUE;
            return TRUE;
        }
        if (button == 0 && ss_state.view == SS_VIEW_FULL_FIT) {
            /* fit 모드 좌클릭 영역 분리:
             *   좌 15%  → prev (반복 클릭으로 연속 네비 — 더블클릭 검출 X)
             *   우 15%  → next (동일)
             *   중앙 70% → 더블클릭 시 1:1 토글, 단일 클릭은 no-op
             *
             * 영역으로 검출 분리 — 좌/우 zone 의 빠른 두 번째 클릭이 1:1
             * 토글로 새는 문제 회피. */
            UINT32 zone_w      = FULL_W * 25 / 100;   /* 180 px */
            INT32  left_end    = (INT32)(FULL_X + zone_w);
            INT32  right_start = (INT32)(FULL_X + FULL_W - zone_w);

            if (px < left_end) {
                last_click_valid = FALSE;
                move_selected(-1);
            } else if (px >= right_start) {
                last_click_valid = FALSE;
                move_selected(+1);
            } else {
                UINT64 now = tsc_rdtsc();
                BOOLEAN dbl = (last_click_valid &&
                               tsc_to_us(now - last_click_tsc) <= DOUBLE_CLICK_US);
                if (dbl) {
                    last_click_valid = FALSE;
                    toggle_fit_11();
                } else {
                    last_click_valid = TRUE;
                    last_click_tsc   = now;
                    last_click_index = 0;
                }
            }
            return TRUE;
        }
        if (button == 0 && ss_state.view == SS_VIEW_FULL_11) {
            /* 1:1 모드 좌클릭 — 더블클릭이면 fit 토글 (fit 모드 더블클릭의
             * 대칭).  단일 클릭은 콘텐츠 영역 안이면 drag 시작; 영역 밖이면
             * no-op (메뉴바/핫키 strip 클릭).  drag 종료는 handle_hover 의
             * button polling. */
            UINT64 now = tsc_rdtsc();
            BOOLEAN dbl = (last_click_valid &&
                           tsc_to_us(now - last_click_tsc) <= DOUBLE_CLICK_US);
            if (dbl) {
                last_click_valid = FALSE;
                ss_state.drag_active = FALSE;   /* 첫 click 의 drag 폐기 */
                toggle_fit_11();
                return TRUE;
            }
            last_click_valid = TRUE;
            last_click_tsc   = now;
            last_click_index = 0;
            if (px >= (INT32)FULL_X && px < (INT32)(FULL_X + FULL_W) &&
                py >= (INT32)FULL_Y && py < (INT32)(FULL_Y + FULL_H)) {
                ss_state.drag_active = TRUE;
                ss_state.drag_last_cx = px;
                ss_state.drag_last_cy = py;
            }
            return TRUE;
        }
        return TRUE;
    }

    /* 그리드 — 우클릭 = exit (호출자 처리: ui_tick 이 setup 으로 pop). */
    if (button == 1) return FALSE;
    if (button != 0) return TRUE;

    /* 메뉴바 F_ile 라벨 클릭 — dropdown 열기. */
    if (hit_test_menubar_file(px, py)) {
        dd_open();
        return TRUE;
    }

    /* View 버튼 hit — focus 옮기고 즉시 발동.  단일 default 버튼이라 click =
     * Enter 등가. */
    if (hit_test_view_button(px, py)) {
        last_click_valid = FALSE;
        ss_state.focus = SS_FOCUS_BUTTON;
        ss_state.dirty = TRUE;
        enter_fullscreen();
        return TRUE;
    }

    /* 리스트 행 hit. */
    INT32 hit = hit_test_list_row(px, py);
    if (hit < 0) {
        /* 빈 영역 클릭 — 더블클릭 chain reset, click 자체는 흡수. */
        last_click_valid = FALSE;
        return TRUE;
    }

    /* 리스트 클릭 = 포커스도 LIST 로 (BUTTON 에 있던 경우 자동 복귀). */
    if (ss_state.focus != SS_FOCUS_LIST) focus_to_list();

    UINT32  hit_idx = (UINT32)hit;
    UINT64  now     = tsc_rdtsc();
    BOOLEAN dbl     = FALSE;
    if (last_click_valid && last_click_index == hit_idx) {
        UINT64 elapsed = tsc_to_us(now - last_click_tsc);
        if (elapsed <= DOUBLE_CLICK_US) dbl = TRUE;
    }

    ss_state.selected = hit_idx;
    clamp_state();
    ss_state.dirty = TRUE;

    if (dbl) {
        last_click_valid = FALSE;
        enter_fullscreen();
    } else {
        last_click_valid = TRUE;
        last_click_index = hit_idx;
        last_click_tsc   = now;
    }
    return TRUE;
}
