/*
 * ui_hostlog.c — Host Log Layer 3 풀스크린 (720×400).
 *
 * 레이아웃 (docs/host/DESIGN-HYPERVISOR-UI.md §App: Host Log):
 *   Row 0      : 메뉴바 (E_dit / V_iew / S_earch, 우측 타이틀)
 *   Row 1      : 외곽 박스 상단 ╔═...═╗ — 좌측에 필터 라벨 `═All═`,
 *                우측에 라인 위치 ` X / Y ` 를 보더에 임베드
 *   Rows 2..22 : 본문 — 라인 텍스트만 (source 는 색 톤으로만 구분,
 *                21 visible rows).  긴 라인은 자동 줄바꿈, 우측 col 79 에
 *                ▲▒▓▼ 스크롤바 (오른쪽 ║ 자리 덮어쓰기)
 *   Row 23     : 외곽 박스 하단 ╚═╝
 *   Row 24     : 핫키 스트립 (F1/F10/F3/C/X/Esc)
 *
 * 로그는 진입 시점 snapshot 으로 frozen — memview 와 동일 (게스트가 Setup
 * 으로 진입 직전 일시정지 상태이므로 앱 안에서 새 로그 발생 거의 없음).
 * 앱을 나갔다 들어오면 새 snapshot.  Clear / Export / Source filter / 메뉴
 * dropdown 은 후속.
 */

#include "ui/ui_hostlog.h"
#include "ui/ui_draw.h"
#include "ui/ui_palette.h"
#include "ui/layer3_chrome.h"
#include "ui/ui_modal.h"        /* Clear confirm 모달 */
#include "ui/ui_setup.h"        /* mark_dirty for Setup-on-return */
#include "ui/ui_toast.h"
#include "render/render_ctx.h"
#include "render/surface.h"
#include "driver/kbd_dev.h"
#include "driver/input_router.h"
#include "fs/meta.h"            /* Export 시 메타파티션에 쓰기 */
#include "tools/serial.h"

#include <efilib.h>

/* Cells a log code point takes on screen (the same rule draw_line draws by):
 * control → 1 ('.'/' '), else ui_cp_cells (full width 2, combining 0). */
static inline UINT32 cell_w_of(UINT32 cp)
{
    return cp < 0x20 ? 1u : ui_cp_cells(cp);
}

/* ================================================================== */
/* Layout                                                              */
/* ================================================================== */

/* 화면 폭/높이 = UI_COLS / UI_ROWS (ui_draw.h).  메뉴바/핫키 행은
 * LAYER3_MENUBAR_ROW / LAYER3_HOTKEY_ROW (layer3_chrome.h). */
#define BOX_TOP_ROW        1
#define BODY_ROW_FIRST     2
#define BODY_ROW_LAST      22
#define BOX_BOT_ROW        23
#define VIS_ROWS           (BODY_ROW_LAST - BODY_ROW_FIRST + 1)   /* 21 */

/* 본문 텍스트 영역 = col 1..78 (외곽 ║ 사이).  source 라벨 없음 — 본문이
 * 좌측 벽부터 BODY_W cell 풀폭으로 사용. */
#define BODY_X_FIRST       1
#define BODY_X_LAST        78
#define BODY_W             (BODY_X_LAST - BODY_X_FIRST + 1)       /* 78 */

/* ================================================================== */
/* Line index                                                          */
/* ================================================================== */
/*
 * 진입·Refresh 시 ring 을 한 번 스캔해 라인 시작 offset + dominant source
 * 를 인덱스로 박는다.  Ring 은 unwrapped 로 다루기 위해 절대 (head 기준)
 * 인덱스를 쓰고, fetch 시점에 (start_byte_idx + i) & MASK 로 wrap.
 *
 * Cap = LINE_INDEX_MAX (4096).  로그가 그보다 많은 라인을 담고 있으면 (드물 —
 * 128 KB / 4096 = 32 byte per line average) 가장 오래된 라인부터 버린다.
 *
 * Visual row 인덱스 (v_rows) — 자동 줄바꿈 결과.  한 log 라인이 LINE_TEXT_W
 * cell 을 넘으면 여러 visual row 로 쪼개진다.  scroll_top, 스크롤바 thumb,
 * 키 네비게이션은 visual row 단위로 동작 — 화면 한 줄 단위 스크롤이 어디서나
 * 자연스럽게 1 row 씩 움직이도록.  Wrap 위치는 draw 와 동일 logic (UTF-8
 * 디코드 + 동일 transliterate rule) 으로 결정하므로 두 경로가 항상 일치.
 */
#define LINE_INDEX_MAX     4096
#define VISUAL_ROW_MAX     8192   /* cap — 평균 line 길이 ≥ 16 byte 가정 시 충분 */

typedef struct {
    UINT32 start;          /* byte offset within snapshot (0..used) */
    UINT8  src;            /* dominant source = source of first byte */
    UINT8  reserved[3];
} log_line_t;

typedef struct {
    UINT32 line_idx;       /* index into lines[] */
    UINT32 byte_offset;    /* byte offset within that log line (0 = first segment) */
} visual_row_t;

static log_line_t    lines[LINE_INDEX_MAX];
static UINT32        line_count;
static visual_row_t  v_rows[VISUAL_ROW_MAX];
static UINT32        v_count;

/* ================================================================== */
/* State                                                               */
/* ================================================================== */

#define FIND_BUF_CAP   33      /* 32 char + null */

static struct {
    BOOLEAN              dirty;
    ui_hostlog_exit_t    exit_request;
    UINT32               scroll_top;        /* 첫 가시 visual row 인덱스 */

    /* Log snapshot — ring 의 byte/src 포인터와 used.  enter 와 F5 Refresh
     * 시 재포착.  ring 은 계속 갱신되지만 우리는 capture 시점 head 로부터
     * `used` byte 를 unwrapped 시퀀스로 본다. */
    const char  *log_buf;
    const UINT8 *log_src;
    UINT32       log_used;
    UINT32       log_head;        /* capture 시점 head — wrap 계산 기준 */

    /* Find modal — memview 패턴 동일.  ASCII text 전용 (log 본문이 text). */
    BOOLEAN              find_active;
    BOOLEAN              find_backward;     /* modal 진입 시 방향 */
    char                 find_buf[FIND_BUF_CAP];
    UINT32               find_len;
    UINT32               find_cur;          /* caret 위치 (0..find_len) */
    char                 find_last_buf[FIND_BUF_CAP];
    UINT32               find_last_len;     /* 0 = last needle 없음 */

    /* Text selection — log_used 기준 byte offset 쌍.  Half-open [start, end)
     * (normalized).  anchor = drag/click 시작점, caret = 현재 끝점.  selection
     * 이 Find 의 search anchor 역할도 겸함 — caret 이라는 별도 개념 없음.
     * collapsed (anchor == caret) = "여기에 캐럿" (시각적 강조 없음, 다음
     * F3 의 출발점). */
    BOOLEAN              sel_active;
    UINT32               sel_anchor;
    UINT32               sel_caret;

    /* Drag mode — click 에서 어떤 종류의 drag 가 시작되었는지 기록.  hover
     * 가 이걸 보고 분기, 스크롤바 영역 클릭이 텍스트 selection 으로 흐르는
     * 일이 없게.  버튼 떼이면 NONE 으로 reset. */
    UINT8                drag_mode;       /* drag_mode_t */

    /* Drag-scroll — DRAG_TEXT 일 때만 의미.  마우스가 body 위/아래로 벗어나면
     * 그 방향으로 자동 스크롤.  throttle 로 tick 률 분주리. */
    INT8                 drag_scroll_dir;
    UINT8                drag_scroll_throttle;

    /* Scrollbar thumb drag — DRAG_THUMB 일 때만 의미.  사용자가 thumb 의 어느
     * cell 을 잡았는지 보존 (드래그 중에도 그 위치가 cursor 따라가게). */
    INT8                 scrollbar_drag_offset;

    /* Scrollbar 화살표 / 트로프 클릭 auto-repeat — DRAG_REPEAT 일 때만.
     * delta = 한 번 fire 마다 스크롤할 라인 (±1 or ±VIS_ROWS).  target 은
     * 트로프 클릭이면 trough_row (thumb 가 거기 닿으면 자동 정지),
     * 화살표면 -1 (정지 조건 없음). */
    INT8                 drag_repeat_delta;
    INT8                 drag_repeat_target;
    UINT8                drag_repeat_throttle;
    BOOLEAN              drag_repeat_initial;

    /* Dropdown 메뉴 — F10 또는 메뉴바 라벨 클릭으로 진입.  Cascade 없음. */
    UINT8                dd_state;          /* DD_CLOSED / DD_OPEN */
    UINT8                dd_menu_idx;       /* 0..DD_N_MAIN-1 */
    UINT8                dd_item_idx;       /* current item */

    /* Clear confirm modal — ui_modal_confirm 띄운 후 응답 대기.  tick 에서
     * modal 사라진 시점에 was_cancelled 검사해 분기. */
    BOOLEAN              pending_clear;

    /* Source filter — 0xFF = All (필터 없음), 그 외 = 특정 LOG_SRC_* 만 표시.
     * 진입 시 0xFF 로 리셋. */
    UINT8                source_filter;
} hl_state;

#define SOURCE_FILTER_ALL 0xFFu

typedef enum {
    DRAG_NONE  = 0,
    DRAG_TEXT,         /* body 본문 좌클릭 — 텍스트 selection */
    DRAG_THUMB,        /* 스크롤바 thumb 좌클릭 — thumb 위치 추적 */
    DRAG_REPEAT,       /* 스크롤바 ▲/▼/트로프 좌클릭 — 누르고 있는 동안 반복 fire */
} drag_mode_t;

/* ================================================================== */
/* Helpers                                                             */
/* ================================================================== */

/* ring 의 i 번째 byte (i = 0..used-1, snapshot 기준).  capture 한 head/used
 * 로부터 wrap 풀어 절대 인덱스로 변환. */
static char ring_byte(UINT32 i)
{
    UINT32 start = (hl_state.log_head - hl_state.log_used) & (SERIAL_LOG_SIZE - 1);
    return hl_state.log_buf[(start + i) & (SERIAL_LOG_SIZE - 1)];
}

static UINT8 ring_src(UINT32 i)
{
    UINT32 start = (hl_state.log_head - hl_state.log_used) & (SERIAL_LOG_SIZE - 1);
    return hl_state.log_src[(start + i) & (SERIAL_LOG_SIZE - 1)];
}

static void capture_log(void)
{
    serial_log_get(&hl_state.log_buf, &hl_state.log_src,
                   &hl_state.log_head, &hl_state.log_used);
}

static UINT32 line_length(UINT32 idx)
{
    if (idx >= line_count) return 0;
    UINT32 start = lines[idx].start;
    UINT32 end   = (idx + 1 < line_count) ? lines[idx + 1].start
                                          : hl_state.log_used;
    /* 끝의 \n 1 byte 제거 */
    if (end > start && (idx + 1 < line_count)) end--;
    return end - start;
}

/* visual_row 인덱스 재계산 — draw_line 의 셀 카운트 logic 과 동일하게
 * UTF-8 디코드 + transliterate 규칙으로 진행.  본문 한 줄 = BODY_W cell.
 * source_filter 가 활성이면 비매칭 라인은 통째로 skip (visual row 안 만듬). */
static void rebuild_visual_rows(void)
{
    v_count = 0;
    for (UINT32 li = 0; li < line_count; li++) {
        if (hl_state.source_filter != SOURCE_FILTER_ALL &&
            lines[li].src != hl_state.source_filter) continue;
        if (v_count >= VISUAL_ROW_MAX) return;
        /* 비어 있는 라인도 한 visual row 차지 */
        v_rows[v_count].line_idx    = li;
        v_rows[v_count].byte_offset = 0;
        v_count++;

        UINT32 start    = lines[li].start;
        UINT32 len      = line_length(li);
        UINT32 byte_off = 0;
        UINT32 cells    = 0;
        while (byte_off < len) {
            unsigned char stage[4] = {0, 0, 0, 0};
            UINT32 avail = (len - byte_off < 4) ? (len - byte_off) : 4;
            for (UINT32 k = 0; k < avail; k++)
                stage[k] = (unsigned char)ring_byte(start + byte_off + k);
            UINT32 cp;
            UINT32 used = ui_decode_utf8(stage, &cp);
            if (cp == '\r') { byte_off += used; continue; }   /* draw 와 동일 — 셀 소비 안 함 */
            UINT32 w = cell_w_of(cp);
            if (cells + w > BODY_W) {          /* 이 글자는 다음 줄로 — 전각이 경계에 걸리면 통째로 */
                if (v_count >= VISUAL_ROW_MAX) return;
                v_rows[v_count].line_idx    = li;
                v_rows[v_count].byte_offset = byte_off;
                v_count++;
                cells = 0;
            }
            byte_off += used;
            cells += w;
        }
    }
}

static void rebuild_index(void)
{
    line_count = 0;
    v_count    = 0;
    if (hl_state.log_used == 0) return;

    UINT32 line_start = 0;
    for (UINT32 i = 0; i < hl_state.log_used; i++) {
        char c = ring_byte(i);
        if (c == '\n') {
            if (line_count < LINE_INDEX_MAX) {
                lines[line_count].start = line_start;
                lines[line_count].src   = ring_src(line_start);
                line_count++;
            } else {
                /* overflow — 가장 오래된 라인 1 개 버리고 끝쪽 하나 추가.
                 * memmove 비용 있지만 LINE_INDEX_MAX=4096 이라 드문 경로. */
                for (UINT32 k = 1; k < LINE_INDEX_MAX; k++) lines[k - 1] = lines[k];
                lines[LINE_INDEX_MAX - 1].start = line_start;
                lines[LINE_INDEX_MAX - 1].src   = ring_src(line_start);
            }
            line_start = i + 1;
        }
    }
    /* 마지막 \n 뒤 trailing partial line — 비어있지 않으면 한 줄로 인덱스. */
    if (line_start < hl_state.log_used && line_count < LINE_INDEX_MAX) {
        lines[line_count].start = line_start;
        lines[line_count].src   = ring_src(line_start);
        line_count++;
    }

    rebuild_visual_rows();
}

static void scroll_to_bottom(void)
{
    if (v_count <= VIS_ROWS) {
        hl_state.scroll_top = 0;
    } else {
        hl_state.scroll_top = v_count - VIS_ROWS;
    }
}

static void clamp_scroll(void)
{
    if (v_count <= VIS_ROWS) {
        hl_state.scroll_top = 0;
        return;
    }
    UINT32 max_top = v_count - VIS_ROWS;
    if (hl_state.scroll_top > max_top) hl_state.scroll_top = max_top;
}

/* Find 섹션의 line/visual-row lookup 헬퍼 — selection / caret 헬퍼가 먼저
 * 참조하므로 forward declare. */
static UINT32 line_of_byte(UINT32 byte_idx);
static UINT32 visual_row_of_match(UINT32 line_idx, UINT32 byte_idx);

/* Scrollbar 헬퍼 — tick (drag_repeat) 가 click 핸들러보다 위쪽에서 정의
 * 되므로 forward declare. */
static void scrollbar_thumb_info(UINT32 *trough_h_out,
                                 UINT32 *thumb_h_out,
                                 UINT32 *thumb_off_out);
static void scroll_by_lines(INT32 delta);

/* Dropdown — render() 가 dd_main 정의 이전에 호출되므로 forward declare. */
static void draw_dropdowns(surface_t *s);

/* ================================================================== */
/* Selection — half-open byte range [start, end)                       */
/* ================================================================== */

/* anchor/caret 정규화.  active 면 TRUE 반환 (collapsed 도 TRUE — start ==
 * end 인 캐럿).  draw 의 highlight 루프는 [start, end) 라 collapsed 면 자연히
 * 강조 0 cell, do_find 는 start/end 를 search anchor 로 그대로 사용. */
static BOOLEAN sel_range(UINT32 *start_out, UINT32 *end_out)
{
    if (!hl_state.sel_active) return FALSE;
    UINT32 a = hl_state.sel_anchor;
    UINT32 c = hl_state.sel_caret;
    if (a <= c) { *start_out = a; *end_out = c; }
    else        { *start_out = c; *end_out = a; }
    return TRUE;
}

static void sel_clear(void)
{
    hl_state.sel_active = FALSE;
    hl_state.dirty = TRUE;
}

static void sel_set(UINT32 start, UINT32 end)
{
    hl_state.sel_active = TRUE;
    hl_state.sel_anchor = start;
    hl_state.sel_caret  = end;
    hl_state.dirty = TRUE;
}

/* v_row + col → byte index.  byte_at_pos 가 픽셀에서 변환하는 것과 동일
 * cell-count 로직, 키보드 caret 이동에서 직접 사용. */
static UINT32 byte_at_v_row_col(UINT32 v_idx, UINT32 target_col)
{
    if (v_count == 0) return 0;
    if (v_idx >= v_count) return hl_state.log_used;
    UINT32 line_idx   = v_rows[v_idx].line_idx;
    UINT32 byte_off   = v_rows[v_idx].byte_offset;
    UINT32 line_start = lines[line_idx].start;
    UINT32 line_len   = line_length(line_idx);

    UINT32 i = byte_off;
    UINT32 drawn = 0;
    while (i < line_len && drawn < target_col) {
        unsigned char stage[4] = {0, 0, 0, 0};
        UINT32 avail = (line_len - i < 4) ? (line_len - i) : 4;
        for (UINT32 k = 0; k < avail; k++)
            stage[k] = (unsigned char)ring_byte(line_start + i + k);
        UINT32 cp;
        UINT32 used = ui_decode_utf8(stage, &cp);
        i += used;
        if (cp == '\r') continue;
        drawn += cell_w_of(cp);
    }
    return line_start + i;
}

/* byte → (v_idx, col).  off-screen 여부와 무관하게 항상 성공 (caret movement
 * 은 화면 밖 위치도 다뤄야 하므로). */
static void byte_to_v_row_col(UINT32 byte_idx, UINT32 *v_idx_out, UINT32 *col_out)
{
    if (line_count == 0 || v_count == 0) {
        *v_idx_out = 0; *col_out = 0; return;
    }
    UINT32 li = line_of_byte(byte_idx);
    UINT32 vr = visual_row_of_match(li, byte_idx);
    UINT32 line_start = lines[li].start;
    UINT32 line_len   = line_length(li);
    UINT32 v_byte_off = v_rows[vr].byte_offset;
    UINT32 target_off = (byte_idx >= line_start) ? (byte_idx - line_start) : 0;
    if (target_off > line_len) target_off = line_len;

    UINT32 i = v_byte_off;
    UINT32 drawn = 0;
    while (i < target_off && drawn < BODY_W) {
        unsigned char stage[4] = {0, 0, 0, 0};
        UINT32 avail = (target_off - i < 4) ? (target_off - i) : 4;
        for (UINT32 k = 0; k < avail; k++)
            stage[k] = (unsigned char)ring_byte(line_start + i + k);
        UINT32 cp;
        UINT32 used = ui_decode_utf8(stage, &cp);
        i += used;
        if (cp == '\r') continue;
        drawn += cell_w_of(cp);
    }
    *v_idx_out = vr;
    *col_out   = drawn;
}

/* 화면 픽셀 → log_used 기준 byte index 매핑.  draw_line 의 cell 카운트
 * 로직과 동일하게 진행해 정확한 글자 경계 도출. */
static UINT32 byte_at_pos(INT32 px, INT32 py)
{
    UINT32 cx = (px > 0) ? (UINT32)(px / (INT32)UI_CELL_W) : 0;
    UINT32 cy = (py > 0) ? (UINT32)(py / (INT32)UI_CELL_H) : 0;

    if (cy < BODY_ROW_FIRST) return 0;
    if (cy > BODY_ROW_LAST)  return hl_state.log_used;

    UINT32 v_idx = hl_state.scroll_top + (cy - BODY_ROW_FIRST);
    if (v_idx >= v_count) return hl_state.log_used;

    UINT32 line_idx   = v_rows[v_idx].line_idx;
    UINT32 byte_off   = v_rows[v_idx].byte_offset;
    UINT32 line_start = lines[line_idx].start;
    UINT32 line_len   = line_length(line_idx);

    if (cx < BODY_X_FIRST) return line_start + byte_off;
    UINT32 target_col = cx - BODY_X_FIRST;       /* 0-based within body */

    UINT32 i     = byte_off;
    UINT32 drawn = 0;
    while (i < line_len && drawn < target_col) {
        unsigned char stage[4] = {0, 0, 0, 0};
        UINT32 avail = (line_len - i < 4) ? (line_len - i) : 4;
        for (UINT32 k = 0; k < avail; k++)
            stage[k] = (unsigned char)ring_byte(line_start + i + k);
        UINT32 cp;
        UINT32 used = ui_decode_utf8(stage, &cp);
        i += used;
        if (cp == '\r') continue;
        drawn += cell_w_of(cp);
    }
    return line_start + i;
}

/* ================================================================== */
/* Find — case-insensitive ASCII substring 검색                        */
/* ================================================================== */

static char ascii_lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

/* 후보 byte 위치가 source_filter 와 호환되는지 검사 — 비매칭 라인의
 * match 는 사용자에게 보이지 않아 혼란만 주므로 skip. */
static BOOLEAN find_byte_in_filter(UINT32 i)
{
    if (hl_state.source_filter == SOURCE_FILTER_ALL) return TRUE;
    if (line_count == 0) return FALSE;
    UINT32 li = line_of_byte(i);
    return lines[li].src == hl_state.source_filter;
}

/* log_used 범위에서 [from, to) 또는 (to, from] 방향으로 needle 검색.
 *   dir = +1 forward (from 부터 증가 방향),
 *   dir = -1 backward (from 부터 감소 방향).
 * 매칭 시 *match_out 에 byte 위치 저장 + TRUE.  대소문자 무시.
 * source_filter 활성이면 비매칭 라인의 hit 는 건너뜀. */
static BOOLEAN find_search(const char *needle, UINT32 nlen,
                           UINT32 from, INT32 dir, UINT32 *match_out)
{
    if (nlen == 0 || nlen > hl_state.log_used) return FALSE;
    UINT32 last = hl_state.log_used - nlen;   /* 가능한 마지막 시작 위치 */
    if (dir > 0) {
        if (from > last) return FALSE;
        for (UINT32 i = from; i <= last; i++) {
            BOOLEAN hit = TRUE;
            for (UINT32 k = 0; k < nlen; k++) {
                if (ascii_lower(ring_byte(i + k)) != ascii_lower(needle[k])) {
                    hit = FALSE; break;
                }
            }
            if (hit && find_byte_in_filter(i)) { *match_out = i; return TRUE; }
            if (i == last) break;             /* unsigned overflow 회피 */
        }
    } else {
        if (from > last) from = last;
        INT32 i = (INT32)from;
        while (i >= 0) {
            BOOLEAN hit = TRUE;
            for (UINT32 k = 0; k < nlen; k++) {
                if (ascii_lower(ring_byte((UINT32)i + k)) != ascii_lower(needle[k])) {
                    hit = FALSE; break;
                }
            }
            if (hit && find_byte_in_filter((UINT32)i)) {
                *match_out = (UINT32)i; return TRUE;
            }
            i--;
        }
    }
    return FALSE;
}

/* match byte 가 속한 log 라인 찾기 — lines[] 이진 탐색.  line_count 가
 * 0 이거나 match 가 마지막 라인 뒤이면 (UINT32)-1 fallback. */
static UINT32 line_of_byte(UINT32 byte_idx)
{
    if (line_count == 0) return 0;
    UINT32 lo = 0, hi = line_count;
    while (lo + 1 < hi) {
        UINT32 mid = (lo + hi) / 2;
        if (lines[mid].start <= byte_idx) lo = mid;
        else                              hi = mid;
    }
    return lo;
}

/* 주어진 log 라인의 visual row 중, 해당 byte_idx 의 라인-내 offset 을
 * 포함하는 visual row 인덱스 반환. */
static UINT32 visual_row_of_match(UINT32 line_idx, UINT32 byte_idx)
{
    UINT32 line_start_byte = lines[line_idx].start;
    UINT32 off = (byte_idx > line_start_byte) ? (byte_idx - line_start_byte) : 0;
    UINT32 best = 0;
    for (UINT32 v = 0; v < v_count; v++) {
        if (v_rows[v].line_idx != line_idx) continue;
        if (v_rows[v].byte_offset > off) break;
        best = v;
    }
    return best;
}

/* 주어진 byte 가 화면 안에 들어오게 scroll_top 조정 (off-screen 일 때만).
 *   _center  = 가운데로 정렬 — Find 결과 등 큰 점프에 적합 (컨텍스트 동시 표시)
 *   _visible = 최소 스크롤 — caret 1줄 이동 등 연속 움직임에 적합 (덜 출렁) */
static void scroll_to_byte_center(UINT32 byte_idx)
{
    if (line_count == 0 || v_count == 0) return;
    UINT32 li  = line_of_byte(byte_idx);
    UINT32 vr  = visual_row_of_match(li, byte_idx);
    UINT32 top = hl_state.scroll_top;
    if (vr < top || vr >= top + VIS_ROWS) {
        UINT32 mid = (VIS_ROWS > 1) ? (VIS_ROWS / 2) : 0;
        hl_state.scroll_top = (vr > mid) ? (vr - mid) : 0;
        clamp_scroll();
    }
}

static void scroll_to_byte_visible(UINT32 byte_idx)
{
    if (line_count == 0 || v_count == 0) return;
    UINT32 li  = line_of_byte(byte_idx);
    UINT32 vr  = visual_row_of_match(li, byte_idx);
    UINT32 top = hl_state.scroll_top;
    if (vr < top) {
        hl_state.scroll_top = vr;
    } else if (vr >= top + VIS_ROWS) {
        hl_state.scroll_top = vr - VIS_ROWS + 1;
    }
    clamp_scroll();
}

/* Find 통합 진입점 — modal accept (F3/Shift+F3) 와 N/Shift+N 모두 이 함수.
 *
 * Search anchor = selection (sel_active 이면 forward=sel.end, backward=sel.start-1).
 * Selection 없으면 log 경계 (forward=byte 0, backward=log_used).  스크롤 위치
 * 무관 — log 뷰가 자동으로 bottom 인 진입 직후에도 F3 가 의미 있는 결과를 줌.
 * Collapsed selection (anchor==caret, 클릭만) 도 캐럿 위치로 동작. */
static void do_find(BOOLEAN backward)
{
    if (hl_state.find_last_len == 0) {
        ui_toast_show("Nothing to find yet");
        return;
    }

    UINT32 sel_s, sel_e;
    BOOLEAN has_sel = sel_range(&sel_s, &sel_e);

    UINT32 from;
    if (has_sel) {
        if (backward) {
            if (sel_s == 0) {
                ui_toast_show("Top of log");
                return;
            }
            from = sel_s - 1;
        } else {
            from = sel_e;
        }
    } else {
        from = backward ? hl_state.log_used : 0;
    }

    UINT32 match;
    BOOLEAN ok = find_search(hl_state.find_last_buf, hl_state.find_last_len,
                             from, backward ? -1 : +1, &match);
    if (!ok) {
        hl_state.sel_active = FALSE;
        ui_toast_show(backward ? "Not found (backward)" : "Not found");
        hl_state.dirty = TRUE;
        return;
    }
    /* 매칭 문자열을 selection 으로 — 사용자가 즉시 결과를 시각적으로 확인. */
    sel_set(match, match + hl_state.find_last_len);
    scroll_to_byte_center(match);
    hl_state.dirty = TRUE;
}

/* ================================================================== */
/* Render — chrome                                                     */
/* ================================================================== */

static void draw_menubar(surface_t *s)
{
    layer3_topbar_begin(s);
    layer3_topbar_slot(s, 1,  "E", "dit");
    layer3_topbar_slot(s, 7,  "V", "iew");
    layer3_topbar_slot(s, 13, "S", "earch");
    layer3_topbar_title(s, "Host Log");
}

static void draw_outer_box(surface_t *s)
{
    layer3_body_box_full(s, BOX_TOP_ROW, BOX_BOT_ROW);
}

static void draw_hotkey_strip(surface_t *s)
{
    layer3_botbar_begin(s);
    layer3_botbar_slot(s, 1,  "F1",  "Help");
    layer3_botbar_slot(s, 10, "F10", "Menu");
    layer3_botbar_slot(s, 20, "F3",  "Find");
    layer3_botbar_slot(s, 29, "C",   "Clear");
    layer3_botbar_slot(s, 38, "X",   "Export");
    layer3_botbar_esc_exit(s);
}

/* ================================================================== */
/* Find modal                                                          */
/* ================================================================== */

#define FIND_BOX_W   48
#define FIND_BOX_H   8

/* PS/2 Set 1 scancode → ASCII (US layout, shift 반영).  memview 의
 * mv_scancode_to_ascii 와 동일 — 향후 공통화 후보. */
static char hl_scancode_to_ascii(UINT16 key)
{
    if (KBD_KEY_IS_E0(key) || key == KBD_KEY_PAUSE) return 0;
    UINT8 sc = (UINT8)(key & 0xFF);
    BOOLEAN shift = kbd_dev_is_pressed(0x2A) || kbd_dev_is_pressed(0x36);

    static const char digits_lo[] = "1234567890";
    static const char digits_up[] = "!@#$%^&*()";
    if (sc >= 0x02 && sc <= 0x0B)
        return shift ? digits_up[sc - 0x02] : digits_lo[sc - 0x02];
    if (sc == 0x0C) return shift ? '_' : '-';
    if (sc == 0x0D) return shift ? '+' : '=';

    static const char row1_lo[] = "qwertyuiop";
    static const char row1_up[] = "QWERTYUIOP";
    if (sc >= 0x10 && sc <= 0x19)
        return shift ? row1_up[sc - 0x10] : row1_lo[sc - 0x10];
    if (sc == 0x1A) return shift ? '{' : '[';
    if (sc == 0x1B) return shift ? '}' : ']';

    static const char row2_lo[] = "asdfghjkl";
    static const char row2_up[] = "ASDFGHJKL";
    if (sc >= 0x1E && sc <= 0x26)
        return shift ? row2_up[sc - 0x1E] : row2_lo[sc - 0x1E];
    if (sc == 0x27) return shift ? ':' : ';';
    if (sc == 0x28) return shift ? '"' : '\'';
    if (sc == 0x29) return shift ? '~' : '`';
    if (sc == 0x2B) return shift ? '|' : '\\';

    static const char row3_lo[] = "zxcvbnm";
    static const char row3_up[] = "ZXCVBNM";
    if (sc >= 0x2C && sc <= 0x32)
        return shift ? row3_up[sc - 0x2C] : row3_lo[sc - 0x2C];
    if (sc == 0x33) return shift ? '<' : ',';
    if (sc == 0x34) return shift ? '>' : '.';
    if (sc == 0x35) return shift ? '?' : '/';

    if (sc == 0x39) return ' ';
    return 0;
}

static void prompt_find(BOOLEAN backward)
{
    hl_state.find_active   = TRUE;
    hl_state.find_backward = backward;
    /* last needle 가 있으면 prefill — memview 와 동일 UX. */
    if (hl_state.find_last_len > 0) {
        for (UINT32 i = 0; i < hl_state.find_last_len; i++)
            hl_state.find_buf[i] = hl_state.find_last_buf[i];
        hl_state.find_buf[hl_state.find_last_len] = 0;
        hl_state.find_len = hl_state.find_last_len;
        hl_state.find_cur = hl_state.find_len;
    } else {
        hl_state.find_buf[0] = 0;
        hl_state.find_len    = 0;
        hl_state.find_cur    = 0;
    }
    hl_state.dirty = TRUE;
}

static void draw_find_modal(surface_t *s)
{
    if (!hl_state.find_active) return;

    UINT32 box_x = (UI_COLS - FIND_BOX_W) / 2;
    UINT32 box_y = (UI_ROWS - FIND_BOX_H) / 2;

    /* 그림자 + 본체 + 더블라인 frame — memview Find 와 동일 패턴. */
    ui_fill_rect(s, (box_x + 1) * UI_CELL_W, (box_y + FIND_BOX_H) * UI_CELL_H,
                 FIND_BOX_W * UI_CELL_W, UI_CELL_H, CGA_DARK_GRAY);
    ui_fill_rect(s, (box_x + FIND_BOX_W) * UI_CELL_W, (box_y + 1) * UI_CELL_H,
                 UI_CELL_W, FIND_BOX_H * UI_CELL_H, CGA_DARK_GRAY);
    ui_fill_rect(s, box_x * UI_CELL_W, box_y * UI_CELL_H,
                 FIND_BOX_W * UI_CELL_W, FIND_BOX_H * UI_CELL_H, UI_PAL_BODY_BG);

    UINT32 px_l = box_x * UI_CELL_W;
    UINT32 px_r = (box_x + FIND_BOX_W - 1) * UI_CELL_W;
    UINT32 py_t = box_y * UI_CELL_H;
    UINT32 py_b = (box_y + FIND_BOX_H - 1) * UI_CELL_H;
    ui_draw_char(s, px_l, py_t, 0xC9, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    ui_draw_char(s, px_r, py_t, 0xBB, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    ui_draw_char(s, px_l, py_b, 0xC8, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    ui_draw_char(s, px_r, py_b, 0xBC, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    for (UINT32 c = 1; c < FIND_BOX_W - 1; c++) {
        ui_draw_char(s, (box_x + c) * UI_CELL_W, py_t, 0xCD, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
        ui_draw_char(s, (box_x + c) * UI_CELL_W, py_b, 0xCD, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    }
    for (UINT32 r = 1; r < FIND_BOX_H - 1; r++) {
        ui_draw_char(s, px_l, (box_y + r) * UI_CELL_H, 0xBA, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
        ui_draw_char(s, px_r, (box_y + r) * UI_CELL_H, 0xBA, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    }

    const char *title = hl_state.find_backward ? "Find Backward" : "Find";
    UINT32 tlen = ui_strwidth_cells(title);
    UINT32 tx   = box_x + (FIND_BOX_W - tlen) / 2;
    ui_draw_string(s, tx, box_y + 1, title, UI_PAL_BODY_ACCENT, UI_PAL_BODY_BG);

    const char *prompt = "Find text:";
    UINT32 plen = ui_strwidth_cells(prompt);
    UINT32 ppx  = box_x + (FIND_BOX_W - plen) / 2;
    ui_draw_string(s, ppx, box_y + 3, prompt, UI_PAL_BODY_TEXT, UI_PAL_BODY_BG);

    /* 입력 필드 — 회색 띠, cursor 자리 색 반전. */
    UINT32 field_w = FIND_BOX_W - 4;
    UINT32 field_x = box_x + 2;
    UINT32 field_y = box_y + 4;
    ui_fill_rect(s, field_x * UI_CELL_W, field_y * UI_CELL_H,
                 field_w * UI_CELL_W, UI_CELL_H, CGA_LIGHT_GRAY);
    UINT32 text_x   = field_x + 1;
    UINT32 text_cap = field_w - 2;
    UINT32 drawn = 0;
    for (UINT32 i = 0; i < hl_state.find_len && drawn < text_cap; i++, drawn++) {
        BOOLEAN at_cursor = (i == hl_state.find_cur);
        UINT32 fg = at_cursor ? CGA_LIGHT_GRAY : CGA_BLACK;
        UINT32 bg = at_cursor ? CGA_BLACK      : CGA_LIGHT_GRAY;
        ui_draw_char(s, (text_x + drawn) * UI_CELL_W, field_y * UI_CELL_H,
                     (UINT8)hl_state.find_buf[i], fg, bg);
    }
    if (hl_state.find_cur == hl_state.find_len && drawn < text_cap) {
        ui_draw_char(s, (text_x + drawn) * UI_CELL_W, field_y * UI_CELL_H,
                     ' ', CGA_LIGHT_GRAY, CGA_BLACK);
    }

    const char *hint = "Enter find  Esc cancel";
    UINT32 hlen = ui_strwidth_cells(hint);
    UINT32 hx   = box_x + (FIND_BOX_W - hlen) / 2;
    ui_draw_string(s, hx, box_y + FIND_BOX_H - 2, hint,
                   UI_PAL_BODY_DIM, UI_PAL_BODY_BG);
}

static void accept_find(void)
{
    /* find_buf → find_last_buf 로 commit (빈 입력이면 마지막 needle 유지). */
    if (hl_state.find_len > 0) {
        for (UINT32 i = 0; i < hl_state.find_len; i++)
            hl_state.find_last_buf[i] = hl_state.find_buf[i];
        hl_state.find_last_buf[hl_state.find_len] = 0;
        hl_state.find_last_len = hl_state.find_len;
    }
    BOOLEAN backward = hl_state.find_backward;
    hl_state.find_active = FALSE;
    do_find(backward);
}

static void cancel_find(void)
{
    hl_state.find_active = FALSE;
    hl_state.dirty = TRUE;
}

/* Find modal 키 핸들러 — printable ASCII, Backspace/Del/←→/Home/End/Enter/Esc.
 * 반환 TRUE 면 modal 이 키를 소비함 (외부 디스패치 skip). */
static BOOLEAN find_handle_key(UINT16 key)
{
    if (!hl_state.find_active) return FALSE;

    if (KBD_KEY_IS_E0(key)) {
        switch (KBD_KEY_CODE(key)) {
        case 0x4B:                                                /* ← */
            if (hl_state.find_cur > 0) { hl_state.find_cur--; hl_state.dirty = TRUE; }
            return TRUE;
        case 0x4D:                                                /* → */
            if (hl_state.find_cur < hl_state.find_len) { hl_state.find_cur++; hl_state.dirty = TRUE; }
            return TRUE;
        case 0x47:                                                /* Home */
            hl_state.find_cur = 0; hl_state.dirty = TRUE; return TRUE;
        case 0x4F:                                                /* End */
            hl_state.find_cur = hl_state.find_len; hl_state.dirty = TRUE; return TRUE;
        case 0x53:                                                /* Delete */
            if (hl_state.find_cur < hl_state.find_len) {
                for (UINT32 i = hl_state.find_cur; i < hl_state.find_len; i++)
                    hl_state.find_buf[i] = hl_state.find_buf[i + 1];
                hl_state.find_len--;
                hl_state.find_buf[hl_state.find_len] = 0;
                hl_state.dirty = TRUE;
            }
            return TRUE;
        default: return TRUE;     /* modal 활성 — 그 외 ext 키 모두 소비 */
        }
    }

    UINT8 sc = (UINT8)(key & 0xFF);
    if (sc == 0x01) { cancel_find(); return TRUE; }      /* Esc */
    if (sc == 0x1C) { accept_find(); return TRUE; }      /* Enter */
    if (sc == 0x0E) {                                    /* Backspace */
        if (hl_state.find_cur > 0) {
            for (UINT32 i = hl_state.find_cur - 1; i < hl_state.find_len; i++)
                hl_state.find_buf[i] = hl_state.find_buf[i + 1];
            hl_state.find_cur--;
            hl_state.find_len--;
            hl_state.find_buf[hl_state.find_len] = 0;
            hl_state.dirty = TRUE;
        }
        return TRUE;
    }

    char ch = hl_scancode_to_ascii(key);
    if (ch >= 0x20 && ch < 0x7F && hl_state.find_len < FIND_BUF_CAP - 1) {
        for (UINT32 i = hl_state.find_len; i > hl_state.find_cur; i--)
            hl_state.find_buf[i] = hl_state.find_buf[i - 1];
        hl_state.find_buf[hl_state.find_cur] = ch;
        hl_state.find_cur++;
        hl_state.find_len++;
        hl_state.find_buf[hl_state.find_len] = 0;
        hl_state.dirty = TRUE;
    }
    return TRUE;
}

/* ================================================================== */
/* Render — content                                                    */
/* ================================================================== */

static UINT32 itoa_u(UINT32 n, char *buf, UINT32 cap)
{
    char tmp[16];
    UINT32 t = 0;
    if (n == 0) tmp[t++] = '0';
    while (n) { tmp[t++] = '0' + n % 10; n /= 10; }
    UINT32 i = 0;
    while (t > 0 && i < cap - 1) buf[i++] = tmp[--t];
    buf[i] = 0;
    return i;
}

/* 상단 보더 임베드 — 좌측 `═<filter>═`, 우측 ` X / Y `.  draw_outer_box 가
 * 채운 `═` 위에 덮어쓴다.  filter 라벨은 정상 텍스트 톤, 카운터는 박스
 * 보더 안의 cell 이므로 양옆 공백을 두어 `═` 와 분리. */
static void draw_topbar_embed(surface_t *s)
{
    UINT32 row = BOX_TOP_ROW;
    UINT32 py  = row * UI_CELL_H;

    /* 좌측 source filter 슬롯 — 활성 필터명 또는 "All". */
    const char *filter;
    switch (hl_state.source_filter) {
    case LOG_SRC_HV:  filter = "UDOS";  break;
    case LOG_SRC_E9:  filter = "0xE9";  break;
    case LOG_SRC_402: filter = "0x402"; break;
    case LOG_SRC_MACRO: filter = "Macro"; break;
    case LOG_SRC_KERNEL: filter = "Kernel"; break;
    default:          filter = "All";   break;
    }
    UINT32 fcol = 1;   /* `╔` 다음 칸부터 */
    ui_draw_char(s, fcol * UI_CELL_W, py, 0xCD /* ═ */,
                 UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    fcol++;
    for (const char *p = filter; *p; p++) {
        ui_draw_char(s, fcol * UI_CELL_W, py, (UINT8)*p,
                     UI_PAL_BODY_TEXT, UI_PAL_BODY_BG);
        fcol++;
    }
    ui_draw_char(s, fcol * UI_CELL_W, py, 0xCD /* ═ */,
                 UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);

    /* 우측 라인 위치 — `X / Y` (snapshot/screenshot 패널과 컨벤션 통일:
     * 좌우 끝 공백 없이 `═` 와 직접 butt, 색 CGA_LIGHT_CYAN).
     * source_filter 인지: 분모 = 필터 통과 라인 수, 분자 = 그 중 현재 화면
     * 첫 줄의 ordinal.  v_rows 의 byte_offset == 0 항목 (라인의 첫 segment)
     * 만 카운트해 필터 안에서의 라인 번호 산출. */
    UINT32 idx = 0, total = 0;
    if (v_count > 0) {
        UINT32 vtop = hl_state.scroll_top;
        if (vtop >= v_count) vtop = v_count - 1;
        for (UINT32 v = 0; v < v_count; v++) {
            if (v_rows[v].byte_offset != 0) continue;
            total++;
            if (v <= vtop) idx = total;
        }
    }
    char buf[32];
    UINT32 i = 0;
    i += itoa_u(idx, buf + i, sizeof(buf) - i);
    if (i + 3 < sizeof(buf)) { buf[i++] = ' '; buf[i++] = '/'; buf[i++] = ' '; }
    i += itoa_u(total, buf + i, sizeof(buf) - i);
    buf[i] = 0;

    /* `╗` 는 col UI_COLS-1.  카운터 마지막 cell 은 UI_COLS-2. */
    UINT32 blen = ui_strwidth_cells(buf);
    UINT32 cx   = UI_COLS - 1 - blen;
    ui_draw_string(s, cx, row, buf, CGA_LIGHT_CYAN, UI_PAL_BODY_BG);
}

static void draw_line(surface_t *s, UINT32 row, UINT32 v_idx)
{
    UINT32 px_row = row * UI_CELL_H;

    /* 행 배경 클리어 (col 1..78) — 본문 Blue */
    ui_fill_rect(s, BODY_X_FIRST * UI_CELL_W, px_row,
                 BODY_W * UI_CELL_W, UI_CELL_H, UI_PAL_BODY_BG);

    if (v_idx >= v_count) return;

    UINT32 line_idx = v_rows[v_idx].line_idx;
    UINT32 byte_off = v_rows[v_idx].byte_offset;
    UINT8  src      = lines[line_idx].src;

    /* 본문 색: src 별로 톤 차별화 (TP7 editor 의 keyword/string 색 분리
     * 비슷한 의도).  라벨이 없으므로 source 식별은 색만으로 — 0xE9 / 0x402
     * 모두 guest debug port, 빨강 등 경고 톤은 피하고 시각 구분만. */
    UINT32 fg_text = UI_PAL_BODY_TEXT;    /* hv default */
    if (src == LOG_SRC_402)      fg_text = CGA_LIGHT_GREEN;
    else if (src == LOG_SRC_E9)  fg_text = CGA_LIGHT_CYAN;
    else if (src == LOG_SRC_MACRO) fg_text = CGA_YELLOW;
    else if (src == LOG_SRC_KERNEL) fg_text = UI_LOG_KERNEL;

    /* line 텍스트 — codepoint 단위로 끊어 그림 (UTF-8 → CP437 transliterate).
     * ring 에서 lookahead 4 byte 가 wrap 가능하므로 작은 stage 버퍼로 복사.
     * NUL 바이트 들어와도 통과 시켜야 — ring 에 의도적으로 NUL 누적된 적
     * 없지만 안전망.  Selection 범위 안 cell 은 bg/fg 반전. */
    UINT32 sel_start = 0, sel_end = 0;
    BOOLEAN has_sel = sel_range(&sel_start, &sel_end);

    UINT32 start = lines[line_idx].start;
    UINT32 len   = line_length(line_idx);
    UINT32 drawn = 0;
    UINT32 i = byte_off;
    while (i < len && drawn < BODY_W) {
        UINT32 byte_global = start + i;     /* 이 cell 의 첫 byte 위치 */
        unsigned char stage[4] = {0, 0, 0, 0};
        UINT32 avail = (len - i < 4) ? (len - i) : 4;
        for (UINT32 k = 0; k < avail; k++) stage[k] = (unsigned char)ring_byte(start + i + k);

        UINT32 cp;
        UINT32 used = ui_decode_utf8(stage, &cp);

        if (cp == '\r') { i += used; continue; }
        if (cp == '\t')     cp = ' ';
        else if (cp < 0x20) cp = '.';
        UINT32 w = cell_w_of(cp);
        if (drawn + w > BODY_W) break;     /* 이 줄의 다음 visual row 가 그린다 */
        i += used;

        BOOLEAN in_sel = has_sel && byte_global >= sel_start && byte_global < sel_end;
        UINT32 cell_fg = in_sel ? CGA_BLACK      : fg_text;
        UINT32 cell_bg = in_sel ? CGA_LIGHT_GRAY : UI_PAL_BODY_BG;
        if (w == 0) continue;              /* 결합 문자 — 칸을 안 쓰고, Host Log 는 겹쳐 그리지 않는다 */
        ui_draw_cp(s, (BODY_X_FIRST + drawn) * UI_CELL_W, px_row, cp, cell_fg, cell_bg);
        drawn += w;
    }
}

static void draw_content(surface_t *s)
{
    for (UINT32 i = 0; i < VIS_ROWS; i++) {
        draw_line(s, BODY_ROW_FIRST + i, hl_state.scroll_top + i);
    }
}

/* byte 위치 → 화면 (screen_row, body_col).  body_col 은 BODY_X_FIRST 시작
 * 으로 0-base 가 아니라 절대 col.  off-screen 또는 데이터 없으면 FALSE.
 * byte_idx 가 line 끝을 넘어가면 마지막 cell 다음 위치 (col = past-end). */
static BOOLEAN byte_to_screen(UINT32 byte_idx, UINT32 *row_out, UINT32 *col_out)
{
    if (line_count == 0 || v_count == 0) return FALSE;
    UINT32 vr, col;
    byte_to_v_row_col(byte_idx, &vr, &col);
    if (vr < hl_state.scroll_top || vr >= hl_state.scroll_top + VIS_ROWS)
        return FALSE;
    *row_out = BODY_ROW_FIRST + (vr - hl_state.scroll_top);
    *col_out = BODY_X_FIRST + col;
    return TRUE;
}

/* Collapsed selection (anchor == caret) 일 때 셀 경계 좌측에 2px 세로 막대.
 * 클릭으로 설정된 search anchor 의 시각 피드백.  Non-collapsed selection 은
 * 본문 하이라이트로 충분히 보이므로 별도 캐럿 표시 안 함. */
static void draw_caret(surface_t *s)
{
    if (!hl_state.sel_active) return;
    if (hl_state.sel_anchor != hl_state.sel_caret) return;

    UINT32 row, col;
    if (!byte_to_screen(hl_state.sel_caret, &row, &col)) return;

    /* col > BODY_X_LAST 면 본문 right wall + 1 (= 스크롤바 자리) — 한 칸
     * 안쪽으로 당겨 마지막 cell 의 우측 모서리에 표시. */
    UINT32 x = col * UI_CELL_W;
    if (col > BODY_X_LAST) x = (BODY_X_LAST + 1) * UI_CELL_W - 2;

    ui_fill_rect(s, x, row * UI_CELL_H, 2, UI_CELL_H, UI_PAL_BODY_TEXT);
}

/* 우측 가장자리 스크롤바 — 본문 row 의 ║ 자리 (col UI_COLS-1) 를 덮어쓴다.
 * 상/하 화살표 + trough(▒) + thumb(▓).  thumb 크기는 가시 비율, 위치는
 * scroll_top / max_scroll 비율로 산출.  v_count <= VIS_ROWS 면 thumb 가
 * trough 전체를 채움. */
static void draw_scrollbar(surface_t *s)
{
    UINT32 col      = UI_COLS - 1;
    UINT32 col_px   = col * UI_CELL_W;
    UINT32 top_row  = BODY_ROW_FIRST;
    UINT32 bot_row  = BODY_ROW_LAST;
    UINT32 trough_h = bot_row - top_row - 1;   /* 19 — rows BODY_ROW_FIRST+1..BODY_ROW_LAST-1 */

    ui_draw_char(s, col_px, top_row * UI_CELL_H,
                 0x1E /* ▲ */, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    ui_draw_char(s, col_px, bot_row * UI_CELL_H,
                 0x1F /* ▼ */, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);

    UINT32 thumb_h, thumb_off;
    if (v_count <= VIS_ROWS) {
        thumb_h   = trough_h;
        thumb_off = 0;
    } else {
        thumb_h = (trough_h * VIS_ROWS) / v_count;
        if (thumb_h == 0) thumb_h = 1;
        UINT32 max_scroll = v_count - VIS_ROWS;
        thumb_off = (hl_state.scroll_top * (trough_h - thumb_h)) / max_scroll;
    }

    for (UINT32 i = 0; i < trough_h; i++) {
        UINT32 row    = top_row + 1 + i;
        BOOLEAN inth  = (i >= thumb_off && i < thumb_off + thumb_h);
        UINT8 glyph   = inth ? 0xB2 /* ▓ */ : 0xB1 /* ▒ */;
        UINT32 color  = inth ? UI_PAL_BODY_TEXT : UI_PAL_BODY_DIM;
        ui_draw_char(s, col_px, row * UI_CELL_H, glyph, color, UI_PAL_BODY_BG);
    }
}

static void render(void)
{
    surface_t *s = &hypervisor_surface;
    if (!s->pixels) return;

    draw_menubar(s);
    draw_outer_box(s);
    draw_topbar_embed(s);
    draw_content(s);
    draw_caret(s);          /* collapsed selection 만 — 본문 위에 얇은 막대 */
    draw_scrollbar(s);
    draw_hotkey_strip(s);
    draw_dropdowns(s);      /* 메뉴 열려있을 때만 */
    draw_find_modal(s);     /* 활성 시만 — dropdown 위에 덮어 그림 */

    s->used.x = 0;
    s->used.y = 0;
    s->used.w = UI_COLS * UI_CELL_W;
    s->used.h = UI_ROWS * UI_CELL_H;
    s->dirty  = s->used;
}

/* ================================================================== */
/* Key handling                                                        */
/* ================================================================== */

/* ================================================================== */
/* Caret movement — 표준 텍스트 에디터 키 모델                          */
/* ================================================================== */

typedef enum {
    CARET_LEFT, CARET_RIGHT, CARET_UP, CARET_DOWN,
    CARET_PAGE_UP, CARET_PAGE_DOWN,
    CARET_LINE_HOME, CARET_LINE_END,
    CARET_DOC_HOME, CARET_DOC_END,
} caret_op_t;

static UINT32 caret_next_byte(UINT32 b)
{
    UINT32 nb = (b < hl_state.log_used) ? b + 1 : hl_state.log_used;
    while (nb < hl_state.log_used && ring_byte(nb) == '\r') nb++;
    return nb;
}

static UINT32 caret_prev_byte(UINT32 b)
{
    if (b == 0) return 0;
    UINT32 pb = b - 1;
    while (pb > 0 && ring_byte(pb) == '\r') pb--;
    return pb;
}

static UINT32 caret_compute(UINT32 caret, caret_op_t op)
{
    switch (op) {
    case CARET_LEFT:     return caret_prev_byte(caret);
    case CARET_RIGHT:    return caret_next_byte(caret);
    case CARET_DOC_HOME: return 0;
    case CARET_DOC_END:  return hl_state.log_used;
    case CARET_LINE_HOME: {
        if (line_count == 0) return 0;
        return lines[line_of_byte(caret)].start;
    }
    case CARET_LINE_END: {
        if (line_count == 0) return 0;
        UINT32 li = line_of_byte(caret);
        return lines[li].start + line_length(li);
    }
    case CARET_UP: case CARET_DOWN:
    case CARET_PAGE_UP: case CARET_PAGE_DOWN: {
        UINT32 vr, col;
        byte_to_v_row_col(caret, &vr, &col);
        INT32 d;
        switch (op) {
        case CARET_UP:        d = -1;                 break;
        case CARET_DOWN:      d = +1;                 break;
        case CARET_PAGE_UP:   d = -(INT32)VIS_ROWS;   break;
        case CARET_PAGE_DOWN: d = +(INT32)VIS_ROWS;   break;
        default:              d = 0;                  break;
        }
        INT32 new_vr = (INT32)vr + d;
        if (new_vr < 0) new_vr = 0;
        if (v_count > 0 && new_vr >= (INT32)v_count) new_vr = (INT32)v_count - 1;
        return byte_at_v_row_col((UINT32)new_vr, col);
    }
    }
    return caret;
}

static UINT32 top_of_view_byte(void)
{
    if (v_count == 0) return 0;
    UINT32 vtop = hl_state.scroll_top;
    if (vtop >= v_count) vtop = v_count - 1;
    return lines[v_rows[vtop].line_idx].start + v_rows[vtop].byte_offset;
}

/* sel_active 가 FALSE 면 top-of-view 에서 caret 활성화 후 이동.  shift = 확장. */
static void caret_move(caret_op_t op, BOOLEAN shift)
{
    if (v_count == 0) return;

    UINT32 cur_caret, cur_anchor;
    if (hl_state.sel_active) {
        cur_caret  = hl_state.sel_caret;
        cur_anchor = hl_state.sel_anchor;
    } else {
        /* 첫 이동 — top-of-view 에서 출발.  Shift 면 그 자리에 anchor 설정. */
        cur_caret = cur_anchor = top_of_view_byte();
    }

    UINT32 new_caret = caret_compute(cur_caret, op);
    hl_state.sel_caret  = new_caret;
    hl_state.sel_anchor = shift ? cur_anchor : new_caret;
    hl_state.sel_active = TRUE;
    scroll_to_byte_visible(new_caret);
    hl_state.dirty = TRUE;
}

static void caret_select_all(void)
{
    if (hl_state.log_used == 0) return;
    hl_state.sel_anchor = 0;
    hl_state.sel_caret  = hl_state.log_used;
    hl_state.sel_active = TRUE;
    hl_state.dirty = TRUE;
}

/* ================================================================== */
/* Clear — confirm modal 후 ring 비우기                                 */
/* ================================================================== */

/* C 핫키 / Edit 메뉴 → confirm modal 띄움.  실제 clear 는 tick 에서 modal
 * dismiss 결과 확인 후 진행. */
static void prompt_clear(void)
{
    if (hl_state.pending_clear) return;
    ui_modal_confirm("Clear Log",
                     "Clear all log entries? This cannot be undone.");
    hl_state.pending_clear = TRUE;
}

/* ================================================================== */
/* Export — 메타파티션 /HOSTLOG/LOG###.TXT 로 auto-save                 */
/* ================================================================== */
/* META 경로는 kernel vfat 마운트 상대경로라 '/' 접두 필수 (meta.c:
 * rel[0] != '/' 면 거부).  백슬래시면 meta_mkdir/open 이 전부 실패해
 * export 가 조용히 안 됨 — auto-dump(/HOSTLOG.TXT)는 슬래시라 됐고. */

#define EXPORT_DIR        "/HOSTLOG"
#define EXPORT_PATH_MAX   24

static void export_path_for(char *out, UINT32 idx)
{
    const char *prefix = EXPORT_DIR "/LOG";
    UINTN i = 0;
    while (prefix[i]) { out[i] = prefix[i]; i++; }
    out[i++] = (char)('0' + (idx / 100) % 10);
    out[i++] = (char)('0' + (idx / 10)  % 10);
    out[i++] = (char)('0' +  idx        % 10);
    out[i++] = '.';
    out[i++] = 'T';
    out[i++] = 'X';
    out[i++] = 'T';
    out[i]   = 0;
}

/* Screenshot 의 find_next_index 와 동일 galloping + binary 검색.  "최소 빈
 * 인덱스" 반환 — 삭제로 생긴 gap 우선 채움.  0..999 범위, 다 차면 VOLUME_FULL. */
static EFI_STATUS export_find_next_index(UINT32 *out_idx)
{
    char path[EXPORT_PATH_MAX];
    export_path_for(path, 0);
    if (!meta_file_exists(path)) { *out_idx = 0; return EFI_SUCCESS; }
    export_path_for(path, 999);
    if (meta_file_exists(path)) return EFI_VOLUME_FULL;

    UINT32 lo = 0, hi = 1;
    while (hi < 1000) {
        export_path_for(path, hi);
        if (!meta_file_exists(path)) break;
        lo = hi;
        hi *= 2;
    }
    if (hi > 999) hi = 999;
    while (lo + 1 < hi) {
        UINT32 mid = lo + (hi - lo) / 2;
        export_path_for(path, mid);
        if (meta_file_exists(path)) lo = mid;
        else hi = mid;
    }
    *out_idx = hi;
    return EFI_SUCCESS;
}

/* 한 라인을 prefix + 본문 + \n 으로 직렬화 → meta_write.  ring wrap 안전한
 * 256 byte 스테이징 버퍼 chunk write.  \r 은 skip, line_length 가 마지막
 * 라인에 trailing \n 포함하는 경우는 effective_len 으로 제거. */
static EFI_STATUS export_write_line(meta_file_t *f, UINT32 li)
{
    UINT8 src = lines[li].src;
    const char *prefix;
    switch (src) {
    case LOG_SRC_HV:  prefix = "[hv  ] "; break;
    case LOG_SRC_E9:  prefix = "[e9  ] "; break;
    case LOG_SRC_402: prefix = "[402 ] "; break;
    case LOG_SRC_MACRO: prefix = "[mac ] "; break;
    case LOG_SRC_KERNEL: prefix = "[kern] "; break;
    default:          prefix = "[??? ] "; break;
    }
    EFI_STATUS st = meta_write(f, prefix, 7);
    if (EFI_ERROR(st)) return st;

    UINT32 start = lines[li].start;
    UINT32 len   = line_length(li);
    if (len > 0 && ring_byte(start + len - 1) == '\n') len--;   /* 마지막 라인 가드 */

    char buf[256];
    UINT32 i = 0;
    while (i < len) {
        UINT32 chunk = 0;
        while (chunk < sizeof(buf) && i < len) {
            char c = ring_byte(start + i);
            i++;
            if (c == '\r') continue;
            buf[chunk++] = c;
        }
        if (chunk > 0) {
            st = meta_write(f, buf, chunk);
            if (EFI_ERROR(st)) return st;
        }
    }
    return meta_write(f, "\n", 1);
}

/* Export 진입점.  out_path 에 저장 경로 (성공 시), out_cap 0 이면 무시.
 * 빈 로그는 EFI_NOT_FOUND — 호출자가 적절한 토스트 표시. */
static EFI_STATUS hostlog_export(char *out_path, UINTN out_cap)
{
    if (out_path && out_cap > 0) out_path[0] = 0;
    if (!meta_is_mounted()) return EFI_NOT_READY;
    if (line_count == 0)    return EFI_NOT_FOUND;

    meta_mkdir(EXPORT_DIR);   /* idempotent */

    UINT32 idx;
    EFI_STATUS st = export_find_next_index(&idx);
    if (EFI_ERROR(st)) return st;

    char path[EXPORT_PATH_MAX];
    export_path_for(path, idx);

    meta_file_t *f = NULL;
    st = meta_open(path, META_MODE_WRITE, &f);
    if (EFI_ERROR(st)) return st;

    for (UINT32 li = 0; li < line_count; li++) {
        st = export_write_line(f, li);
        if (EFI_ERROR(st)) {
            meta_close(f);
            if (meta_file_exists(path)) meta_unlink(path);   /* partial 잔존 금지 */
            return EFI_DEVICE_ERROR;
        }
    }
    meta_close(f);

    if (out_path && out_cap > 0) {
        UINTN i = 0;
        while (path[i] && i + 1 < out_cap) { out_path[i] = path[i]; i++; }
        out_path[i] = 0;
    }
    return EFI_SUCCESS;
}

/* 사용자 액션 (X 핫키 / Edit 메뉴) — Export 실행 후 토스트 보고. */
static void do_export(void)
{
    char path[EXPORT_PATH_MAX];
    EFI_STATUS st = hostlog_export(path, sizeof(path));
    switch (st) {
    case EFI_SUCCESS: {
        /* "Exported to <path>" — path 길이 8.3 이라 토스트 한 줄 안에 들어감. */
        char msg[64];
        const char *p = "Exported to ";
        UINTN i = 0;
        while (*p && i + 1 < sizeof(msg)) msg[i++] = *p++;
        for (UINTN k = 0; path[k] && i + 1 < sizeof(msg); k++) msg[i++] = path[k];
        msg[i] = 0;
        ui_toast_show(msg);
        return;
    }
    case EFI_NOT_READY:    ui_toast_show("Export failed: meta partition not mounted"); return;
    case EFI_NOT_FOUND:    ui_toast_show("Nothing to export");                          return;
    case EFI_VOLUME_FULL:  ui_toast_show("Export failed: too many log files");          return;
    default:               ui_toast_show("Export failed");                              return;
    }
}

/* ================================================================== */
/* F1 General Help                                                     */
/* ================================================================== */
/* Setup F1 과 같은 컨셉: 메타 설명만 (이게 무엇이고 / 소스 라벨이 뭘 의미하고 /
 * 언제 갱신되나).  키 목록은 보텀바 + Edit/View/Search 드롭다운 shortcut 표시
 * 가 책임 — 본문 중복 회피. */
static void show_help(void)
{
    static const char *const help_lines[] = {
        "",
        "Host Log captures debug output from the",
        "running system.  Useful for inspecting",
        "low-level events.",
        "",
        "Sources tagged on each line:",
        "  UDOS   - this app itself",
        "  0xE9   - guest debug port 0xE9",
        "           (Bochs e9-hack)",
        "  0x402  - guest debug port 0x402",
        "           (SeaBIOS, QEMU)",
        "",
        "Use View > <source> to filter by source.",
        "",
        "The log is a snapshot taken when you open",
        "this app.  Exit and re-enter to refresh.",
    };
    ui_modal_info_lines("General Help", help_lines,
                        sizeof(help_lines) / sizeof(help_lines[0]),
                        UI_MODAL_LINES_LEFT);
    hl_state.dirty = TRUE;
}

/* ================================================================== */
/* Dropdown menu — F10 또는 메뉴바 라벨 클릭, cascade 없음                */
/* ================================================================== */

#define DD_CLOSED  0
#define DD_OPEN    1

typedef enum {
    DD_ACTION = 0,
    DD_SEPARATOR,
} dd_kind_t;

typedef struct {
    dd_kind_t    kind;
    const char  *label;
    const char  *shortcut;            /* NULL 가능 */
    BOOLEAN    (*is_checked)(void);   /* NULL 가능; TRUE 면 우측에 ● 표시 (shortcut 대체) */
    void       (*on_activate)(void);
} dd_item_t;

typedef struct {
    const dd_item_t *items;
    UINT8            n_items;
    UINT32           label_col;       /* menubar 라벨 시작 col (박스 정렬) */
} dd_menu_t;

/* Source filter — 진입점: 클릭 시 필터 설정 + visual_row 재인덱스. */
static void source_filter_set(UINT8 src)
{
    if (hl_state.source_filter == src) return;
    hl_state.source_filter = src;
    rebuild_visual_rows();
    clamp_scroll();
    hl_state.dirty = TRUE;
}

/* 액션 wrapper — 기존 핸들러 호출. */
static void dd_act_select_all(void)   { caret_select_all(); }
static void dd_act_clear(void)        { prompt_clear(); }
static void dd_act_export(void)       { do_export(); }
static void dd_act_filter_all(void)   { source_filter_set(SOURCE_FILTER_ALL); }
static void dd_act_filter_udos(void)  { source_filter_set(LOG_SRC_HV);  }
static void dd_act_filter_e9(void)    { source_filter_set(LOG_SRC_E9);  }
static void dd_act_filter_402(void)   { source_filter_set(LOG_SRC_402); }
static void dd_act_filter_macro(void) { source_filter_set(LOG_SRC_MACRO); }
static void dd_act_filter_kernel(void) { source_filter_set(LOG_SRC_KERNEL); }
static void dd_act_find_fwd(void)     { prompt_find(FALSE); }
static void dd_act_find_bwd(void)     { prompt_find(TRUE);  }
static void dd_act_find_next(void)    { do_find(FALSE);     }
static void dd_act_find_prev(void)    { do_find(TRUE);      }

/* View 항목 is_checked — 현재 source_filter 와 같으면 ● 표시. */
static BOOLEAN view_chk_all(void)  { return hl_state.source_filter == SOURCE_FILTER_ALL; }
static BOOLEAN view_chk_udos(void) { return hl_state.source_filter == LOG_SRC_HV;  }
static BOOLEAN view_chk_e9(void)   { return hl_state.source_filter == LOG_SRC_E9;  }
static BOOLEAN view_chk_402(void)  { return hl_state.source_filter == LOG_SRC_402; }
static BOOLEAN view_chk_macro(void) { return hl_state.source_filter == LOG_SRC_MACRO; }
static BOOLEAN view_chk_kernel(void) { return hl_state.source_filter == LOG_SRC_KERNEL; }

static const dd_item_t edit_items[] = {
    { DD_ACTION,    "Select All",  "Ctrl+A", NULL, dd_act_select_all },
    { DD_SEPARATOR, NULL,           NULL,    NULL, NULL              },
    { DD_ACTION,    "Clear",       "C",      NULL, dd_act_clear      },
    { DD_ACTION,    "Export...",   "X",      NULL, dd_act_export     },
};

static const dd_item_t view_items[] = {
    { DD_ACTION,    "All",   NULL, view_chk_all,  dd_act_filter_all  },
    { DD_ACTION,    "UDOS",  NULL, view_chk_udos, dd_act_filter_udos },
    { DD_ACTION,    "0xE9",  NULL, view_chk_e9,   dd_act_filter_e9   },
    { DD_ACTION,    "0x402", NULL, view_chk_402,  dd_act_filter_402  },
    { DD_ACTION,    "Macro", NULL, view_chk_macro, dd_act_filter_macro },
    { DD_ACTION,    "Kernel", NULL, view_chk_kernel, dd_act_filter_kernel },
};

static const dd_item_t search_items[] = {
    { DD_ACTION,    "Find...",          "F3",       NULL, dd_act_find_fwd  },
    { DD_ACTION,    "Find Backward...", "Shift+F3", NULL, dd_act_find_bwd  },
    { DD_SEPARATOR, NULL,                NULL,      NULL, NULL             },
    { DD_ACTION,    "Find Next",        "N",        NULL, dd_act_find_next },
    { DD_ACTION,    "Find Previous",    "Shift+N",  NULL, dd_act_find_prev },
};

#define DD_N_MAIN 3
static const dd_menu_t dd_main[DD_N_MAIN] = {
    { edit_items,   4, 1  },     /* E_dit  col 1 */
    { view_items,   sizeof view_items / sizeof view_items[0], 7 },     /* V_iew  col 7 */
    { search_items, 5, 13 },     /* S_earch col 13 */
};

static UINT32 dd_strlen(const char *s)
{
    UINT32 n = 0;
    if (s) while (s[n]) n++;
    return n;
}

static UINT32 dd_menu_width(const dd_menu_t *menu)
{
    UINT32 max_label = 0, max_right = 0;
    for (UINT8 i = 0; i < menu->n_items; i++) {
        const dd_item_t *it = &menu->items[i];
        if (it->kind == DD_SEPARATOR) continue;
        UINT32 ll = dd_strlen(it->label);
        if (ll > max_label) max_label = ll;
        UINT32 rl = it->shortcut ? dd_strlen(it->shortcut) : 0;
        if (it->is_checked && rl < 1) rl = 1;     /* ● 한 cell */
        if (rl > max_right) max_right = rl;
    }
    UINT32 inner = max_label;
    if (max_right > 0) inner += 2 + max_right;
    return inner + 4;     /* 좌우 border 1 + padding 1 */
}

static UINT8 dd_first_selectable(const dd_menu_t *menu)
{
    for (UINT8 i = 0; i < menu->n_items; i++)
        if (menu->items[i].kind != DD_SEPARATOR) return i;
    return 0;
}

static UINT8 dd_last_selectable(const dd_menu_t *menu)
{
    for (INT32 i = (INT32)menu->n_items - 1; i >= 0; i--)
        if (menu->items[i].kind != DD_SEPARATOR) return (UINT8)i;
    return 0;
}

static BOOLEAN dd_is_open(void) { return hl_state.dd_state == DD_OPEN; }

static void dd_open(UINT8 menu_idx)
{
    if (menu_idx >= DD_N_MAIN) return;
    hl_state.dd_state    = DD_OPEN;
    hl_state.dd_menu_idx = menu_idx;
    hl_state.dd_item_idx = dd_first_selectable(&dd_main[menu_idx]);
    hl_state.dirty = TRUE;
}

static void dd_close(void)
{
    hl_state.dd_state = DD_CLOSED;
    hl_state.dirty = TRUE;
}

static void dd_move(INT32 delta)
{
    const dd_menu_t *menu = &dd_main[hl_state.dd_menu_idx];
    INT32 n = menu->n_items;
    INT32 i = hl_state.dd_item_idx;
    while (1) {
        i += delta;
        if (i < 0 || i >= n) return;
        if (menu->items[i].kind == DD_SEPARATOR) continue;
        hl_state.dd_item_idx = (UINT8)i;
        hl_state.dirty = TRUE;
        return;
    }
}

static void dd_switch_menu(UINT8 dst)
{
    if (dst >= DD_N_MAIN) return;
    hl_state.dd_menu_idx = dst;
    hl_state.dd_item_idx = dd_first_selectable(&dd_main[dst]);
    hl_state.dirty = TRUE;
}

static void dd_activate_current(void)
{
    const dd_menu_t *menu = &dd_main[hl_state.dd_menu_idx];
    const dd_item_t *it = &menu->items[hl_state.dd_item_idx];
    if (it->kind == DD_SEPARATOR) return;
    dd_close();
    if (it->on_activate) it->on_activate();
}

static void dd_handle_key(UINT16 key)
{
    if (KBD_KEY_IS_E0(key)) {
        switch (KBD_KEY_CODE(key)) {
        case 0x48: dd_move(-1); return;                              /* ↑ */
        case 0x50: dd_move(+1); return;                              /* ↓ */
        case 0x4B:                                                   /* ← */
            if (hl_state.dd_menu_idx > 0)
                dd_switch_menu(hl_state.dd_menu_idx - 1);
            return;
        case 0x4D:                                                   /* → */
            if (hl_state.dd_menu_idx + 1 < DD_N_MAIN)
                dd_switch_menu(hl_state.dd_menu_idx + 1);
            return;
        case 0x47:                                                   /* Home */
            hl_state.dd_item_idx = dd_first_selectable(&dd_main[hl_state.dd_menu_idx]);
            hl_state.dirty = TRUE; return;
        case 0x4F:                                                   /* End */
            hl_state.dd_item_idx = dd_last_selectable(&dd_main[hl_state.dd_menu_idx]);
            hl_state.dirty = TRUE; return;
        default: return;
        }
    }
    UINT8 sc = (UINT8)(key & 0xFF);
    if (sc == 0x01) { dd_close();             return; }              /* Esc — defensive */
    if (sc == 0x1C) { dd_activate_current();  return; }              /* Enter */
}

static void dd_draw_menu(surface_t *s, const dd_menu_t *menu,
                         UINT32 box_x, UINT32 box_y, UINT8 sel_idx)
{
    UINT32 w = dd_menu_width(menu);
    UINT32 h = menu->n_items + 2;

    /* 그림자 */
    ui_fill_rect(s, (box_x + 1) * UI_CELL_W, (box_y + h) * UI_CELL_H,
                 w * UI_CELL_W, UI_CELL_H, CGA_DARK_GRAY);
    ui_fill_rect(s, (box_x + w) * UI_CELL_W, (box_y + 1) * UI_CELL_H,
                 UI_CELL_W, h * UI_CELL_H, CGA_DARK_GRAY);

    /* 본체 + 더블라인 frame */
    ui_fill_rect(s, box_x * UI_CELL_W, box_y * UI_CELL_H,
                 w * UI_CELL_W, h * UI_CELL_H, UI_PAL_BODY_BG);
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

    /* 항목 */
    for (UINT8 i = 0; i < menu->n_items; i++) {
        const dd_item_t *it = &menu->items[i];
        UINT32 row = box_y + 1 + i;
        if (it->kind == DD_SEPARATOR) {
            ui_draw_char(s, px_l, row * UI_CELL_H, 0xCC,
                         UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
            ui_draw_char(s, px_r, row * UI_CELL_H, 0xB9,
                         UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
            for (UINT32 c = 1; c < w - 1; c++)
                ui_draw_char(s, (box_x + c) * UI_CELL_W, row * UI_CELL_H, 0xCD,
                             UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
            continue;
        }
        BOOLEAN selected = (i == sel_idx);
        UINT32 bg = selected ? UI_PAL_SELECT_BG   : UI_PAL_BODY_BG;
        UINT32 fg = selected ? UI_PAL_SELECT_TEXT : UI_PAL_BODY_TEXT;
        ui_fill_rect(s, (box_x + 1) * UI_CELL_W, row * UI_CELL_H,
                     (w - 2) * UI_CELL_W, UI_CELL_H, bg);
        ui_draw_string(s, box_x + 2, row, it->label, fg, bg);
        /* 우측 영역: is_checked 가 활성이면 ● (shortcut 자리 대체),
         * 아니면 shortcut 문자열. */
        if (it->is_checked && it->is_checked()) {
            ui_draw_char(s, (box_x + w - 3) * UI_CELL_W, row * UI_CELL_H,
                         0x07 /* ● */, fg, bg);
        } else if (it->shortcut) {
            UINT32 sl = dd_strlen(it->shortcut);
            ui_draw_string(s, box_x + w - 2 - sl, row, it->shortcut, fg, bg);
        }
    }
}

static void draw_dropdowns(surface_t *s)
{
    if (!dd_is_open()) return;
    const dd_menu_t *m = &dd_main[hl_state.dd_menu_idx];
    UINT32 box_y = LAYER3_MENUBAR_ROW + 1;
    dd_draw_menu(s, m, m->label_col, box_y, hl_state.dd_item_idx);
}

/* 메뉴바 라벨 hit-test — px,py 가 라벨 영역이면 menu idx, 아니면 0xFF. */
static UINT8 hit_test_menubar(INT32 px, INT32 py)
{
    INT32 y0 = (INT32)(LAYER3_MENUBAR_ROW * UI_CELL_H);
    INT32 y1 = y0 + (INT32)UI_CELL_H;
    if (py < y0 || py >= y1 || px < 0) return 0xFF;
    INT32 cx = px / (INT32)UI_CELL_W;
    if (cx >= 1  && cx <= 4)  return 0;       /* E_dit   */
    if (cx >= 7  && cx <= 10) return 1;       /* V_iew   */
    if (cx >= 13 && cx <= 18) return 2;       /* S_earch */
    return 0xFF;
}

static INT32 hit_test_dropdown(INT32 px, INT32 py)
{
    if (!dd_is_open()) return -1;
    const dd_menu_t *m = &dd_main[hl_state.dd_menu_idx];
    UINT32 w = dd_menu_width(m);
    UINT32 box_y = LAYER3_MENUBAR_ROW + 1;
    INT32 x0 = (INT32)(m->label_col * UI_CELL_W);
    INT32 x1 = x0 + (INT32)(w * UI_CELL_W);
    INT32 y0 = (INT32)(box_y * UI_CELL_H);
    INT32 y1 = y0 + (INT32)((m->n_items + 2) * UI_CELL_H);
    if (px < x0 || px >= x1 || py < y0 || py >= y1) return -1;
    INT32 row_inside = (py - y0) / (INT32)UI_CELL_H - 1;
    if (row_inside < 0 || row_inside >= (INT32)m->n_items) return -1;
    if (m->items[row_inside].kind == DD_SEPARATOR) return -1;
    return row_inside;
}

/* ================================================================== */
/* Public API                                                          */
/* ================================================================== */

void ui_hostlog_enter(void)
{
    hl_state.exit_request = UI_HOSTLOG_EXIT_NONE;
    /* 재진입 시 stale 상태 clean — find 모달 / dropdown / selection / drag /
     * source filter (All 로 리셋). */
    hl_state.find_active   = FALSE;
    hl_state.sel_active    = FALSE;
    hl_state.dd_state      = DD_CLOSED;
    hl_state.drag_mode     = DRAG_NONE;
    hl_state.source_filter = SOURCE_FILTER_ALL;
    capture_log();
    rebuild_index();
    scroll_to_bottom();
    /* 동기 렌더 — Setup·Snapshot 의 enter 와 동일 패턴.  미루면 첫 프레임
     * 동안 LAYER_HYPERVISOR_ONLY 가 stale 픽셀을 풀스크린으로 늘려 화면이
     * 한 프레임 깨진다. */
    render();
    hl_state.dirty = FALSE;
    serial_print("[ui-hostlog] enter\n");
}

void ui_hostlog_leave(void)
{
    hl_state.dirty        = FALSE;
    hl_state.exit_request = UI_HOSTLOG_EXIT_NONE;
    serial_print("[ui-hostlog] leave\n");
}

void ui_hostlog_handle_key(UINT16 key, BOOLEAN down)
{
    if (!down) return;

    /* Find modal 활성 시 모달이 모든 키 소비 — 외부 디스패치 skip. */
    if (find_handle_key(key)) return;

    /* Dropdown 열려있으면 그 안에서 키 처리 — 외부 디스패치 skip. */
    if (dd_is_open()) { dd_handle_key(key); return; }

    /* F10 — 첫 메뉴 (E_dit) 열기. */
    if (!KBD_KEY_IS_E0(key) && (UINT8)(key & 0xFF) == 0x44) {
        dd_open(0);
        return;
    }

    BOOLEAN shift = kbd_dev_is_pressed(0x2A) || kbd_dev_is_pressed(0x36);
    BOOLEAN ctrl  = kbd_dev_is_pressed(0x1D);

    if (KBD_KEY_IS_E0(key)) {
        switch (KBD_KEY_CODE(key)) {
        case 0x48: caret_move(CARET_UP,    shift);                       return;  /* ↑ */
        case 0x50: caret_move(CARET_DOWN,  shift);                       return;  /* ↓ */
        case 0x4B: caret_move(CARET_LEFT,  shift);                       return;  /* ← */
        case 0x4D: caret_move(CARET_RIGHT, shift);                       return;  /* → */
        case 0x47: caret_move(ctrl ? CARET_DOC_HOME : CARET_LINE_HOME,
                              shift);                                    return;  /* Home / Ctrl+Home */
        case 0x4F: caret_move(ctrl ? CARET_DOC_END  : CARET_LINE_END,
                              shift);                                    return;  /* End / Ctrl+End */
        case 0x49: caret_move(CARET_PAGE_UP,   shift);                   return;  /* PgUp */
        case 0x51: caret_move(CARET_PAGE_DOWN, shift);                   return;  /* PgDn */
        default: return;
        }
    }

    UINT8 sc = (UINT8)(key & 0xFF);

    /* Ctrl+A — Select All. */
    if (sc == 0x1E && ctrl) { caret_select_all();                        return; }

    switch (sc) {
    case 0x2D:                                                                    /* X */
        do_export();
        return;
    case 0x2E:                                                                    /* C */
        prompt_clear();
        return;
    case 0x3D:                                                                    /* F3 */
        prompt_find(shift);
        return;
    case 0x31:                                                                    /* N */
        do_find(shift);
        return;
    case 0x3B:                                                                    /* F1 — General Help */
        show_help();
        return;
    default: return;
    }
}

BOOLEAN ui_hostlog_handle_escape(void)
{
    /* Esc 단계적 dismiss — dropdown → modal → selection, 다 비면 app 종료. */
    if (dd_is_open()) {
        dd_close();
        return TRUE;
    }
    if (hl_state.find_active) {
        cancel_find();
        return TRUE;
    }
    if (hl_state.sel_active) {
        sel_clear();
        return TRUE;
    }
    return FALSE;
}

void ui_hostlog_tick(void)
{
    /* Clear confirm modal dismiss 분기 — modal 이 닫혔는데 플래그 남아있으면
     * 사용자 응답 검사.  was_cancelled() FALSE = Yes 확인 → ring 비움. */
    if (hl_state.pending_clear && !ui_modal_is_visible()) {
        hl_state.pending_clear = FALSE;
        if (!ui_modal_was_cancelled()) {
            serial_log_clear();
            capture_log();
            rebuild_index();
            hl_state.sel_active = FALSE;
            scroll_to_bottom();
            ui_toast_show("Log cleared");
        }
        hl_state.dirty = TRUE;
    }

    /* 모든 drag 종료 감지 — hover 는 cursor 움직여야 fire 되므로 가만히
     * 떼면 못 잡음.  tick 에서 button 상태 폴링해 drag_mode reset. */
    if (hl_state.drag_mode != DRAG_NONE && !input_router_button_held(0)) {
        hl_state.drag_mode       = DRAG_NONE;
        hl_state.drag_scroll_dir = 0;
    }

    /* DRAG_REPEAT — 스크롤바 ▲/▼/트로프 누르고 있는 동안 auto-repeat.
     * 최초 fire 는 click 시점에 이미 끝남.  여기선 delay (initial) 후 빠른
     * 반복 (rate).  트로프는 thumb 이 클릭 지점에 닿으면 자동 정지. */
    if (hl_state.drag_mode == DRAG_REPEAT) {
        hl_state.drag_repeat_throttle++;
        UINT8 thr = hl_state.drag_repeat_initial ? 12 : 2;   /* 첫 반복까지 ~12, 이후 빠르게 */
        if (hl_state.drag_repeat_throttle >= thr) {
            hl_state.drag_repeat_throttle = 0;
            hl_state.drag_repeat_initial  = FALSE;

            BOOLEAN should_fire = TRUE;
            if (hl_state.drag_repeat_target >= 0) {
                UINT32 trough_h, thumb_h, thumb_off;
                scrollbar_thumb_info(&trough_h, &thumb_h, &thumb_off);
                INT32 target = hl_state.drag_repeat_target;
                if (hl_state.drag_repeat_delta < 0) {
                    /* page up — thumb_off 가 target 까지 내려오면 정지 */
                    if ((INT32)thumb_off <= target) should_fire = FALSE;
                } else {
                    /* page down — thumb_off + thumb_h 가 target 을 넘으면 정지 */
                    if ((INT32)(thumb_off + thumb_h) > target) should_fire = FALSE;
                }
            }
            if (should_fire) scroll_by_lines(hl_state.drag_repeat_delta);
        }
    }

    /* Drag-scroll — DRAG_TEXT 에서 body 밖 overflow 시 자동 스크롤.
     * tick 률 (~60 Hz 가정) 대비 2 분주리 = ~30 Hz 스크롤. */
    if (hl_state.drag_mode == DRAG_TEXT && hl_state.drag_scroll_dir != 0) {
        if (!input_router_button_held(0)) {
            hl_state.drag_scroll_dir = 0;
            hl_state.drag_scroll_throttle = 0;
        } else {
            hl_state.drag_scroll_throttle++;
            if (hl_state.drag_scroll_throttle >= 2) {
                hl_state.drag_scroll_throttle = 0;
                INT32 new_top = (INT32)hl_state.scroll_top + hl_state.drag_scroll_dir;
                if (new_top < 0) new_top = 0;
                UINT32 max_top = (v_count > VIS_ROWS) ? (v_count - VIS_ROWS) : 0;
                if (new_top > (INT32)max_top) new_top = (INT32)max_top;
                if ((UINT32)new_top != hl_state.scroll_top) {
                    hl_state.scroll_top = (UINT32)new_top;
                    /* 현재 cursor x 와 clamped y 로 sel_caret 갱신 — 스크롤로
                     * 새 라인이 들어오면 selection 이 자연스럽게 그쪽까지 확장. */
                    INT32 cx, cy;
                    input_router_get_cursor(&cx, &cy);
                    INT32 effective_py = (hl_state.drag_scroll_dir < 0)
                        ? (INT32)(BODY_ROW_FIRST * UI_CELL_H)
                        : (INT32)(BODY_ROW_LAST  * UI_CELL_H);
                    hl_state.sel_caret  = byte_at_pos(cx, effective_py);
                    hl_state.sel_active = TRUE;
                    hl_state.dirty = TRUE;
                }
            }
        }
    }

    if (hl_state.dirty) {
        render();
        hl_state.dirty = FALSE;
    }
}

ui_hostlog_exit_t ui_hostlog_consume_exit_request(void)
{
    ui_hostlog_exit_t r = hl_state.exit_request;
    hl_state.exit_request = UI_HOSTLOG_EXIT_NONE;
    return r;
}

/* 스크롤바 thumb 기하 — draw_scrollbar 와 동일 공식.  trough_h 는 trough
 * 행 수, thumb_h/off 는 trough 내 thumb 의 크기/시작 row (0-based). */
static void scrollbar_thumb_info(UINT32 *trough_h_out,
                                 UINT32 *thumb_h_out,
                                 UINT32 *thumb_off_out)
{
    UINT32 trough_h = BODY_ROW_LAST - BODY_ROW_FIRST - 1;   /* 19 */
    UINT32 thumb_h, thumb_off;
    if (v_count <= VIS_ROWS) {
        thumb_h   = trough_h;
        thumb_off = 0;
    } else {
        thumb_h = (trough_h * VIS_ROWS) / v_count;
        if (thumb_h == 0) thumb_h = 1;
        UINT32 max_scroll = v_count - VIS_ROWS;
        thumb_off = (hl_state.scroll_top * (trough_h - thumb_h)) / max_scroll;
    }
    *trough_h_out   = trough_h;
    *thumb_h_out    = thumb_h;
    *thumb_off_out  = thumb_off;
}

static void scroll_by_lines(INT32 delta)
{
    if (v_count == 0) return;
    INT32 new_top = (INT32)hl_state.scroll_top + delta;
    if (new_top < 0) new_top = 0;
    UINT32 max_top = (v_count > VIS_ROWS) ? (v_count - VIS_ROWS) : 0;
    if (new_top > (INT32)max_top) new_top = (INT32)max_top;
    if ((UINT32)new_top != hl_state.scroll_top) {
        hl_state.scroll_top = (UINT32)new_top;
        hl_state.dirty = TRUE;
    }
}

/* 마우스 — body 좌클릭 = 텍스트 selection drag, 우측 col 79 좌클릭 =
 * 스크롤바 (▲▼ 클릭, 트로프 클릭 = 페이지 스크롤, thumb 클릭 = 드래그 시작).
 * 우/중 클릭은 무시 (소비만 — host 가 exit 으로 해석하지 않게). */
BOOLEAN ui_hostlog_handle_click(INT32 px, INT32 py, UINT8 button)
{
    /* 우클릭 = Esc 동일 캐스케이드 — dropdown / modal / selection 차례로
     * dismiss, 다 비면 host 가 SETUP 으로 빠짐. */
    if (button == 1) {
        if (ui_hostlog_handle_escape()) return TRUE;
        return FALSE;
    }
    if (button != 0) return TRUE;

    /* Dropdown 활성 시 클릭 처리:
     *   - 메뉴바 다른 라벨 클릭 → 그 메뉴로 전환
     *   - 같은 메뉴 박스 안 항목 클릭 → 활성화
     *   - 그 외 위치 클릭 → 메뉴 닫고 흡수 (본문 selection 시작 안 함) */
    if (dd_is_open()) {
        UINT8 mb = hit_test_menubar(px, py);
        if (mb != 0xFF) {
            dd_switch_menu(mb);
            return TRUE;
        }
        INT32 row = hit_test_dropdown(px, py);
        if (row >= 0) {
            hl_state.dd_item_idx = (UINT8)row;
            dd_activate_current();
            return TRUE;
        }
        dd_close();
        return TRUE;
    }

    /* 메뉴바 라벨 클릭 → 해당 메뉴 열기. */
    UINT8 mb = hit_test_menubar(px, py);
    if (mb != 0xFF) {
        dd_open(mb);
        return TRUE;
    }

    UINT32 cx = (px > 0) ? (UINT32)(px / (INT32)UI_CELL_W) : 0;
    UINT32 cy = (py > 0) ? (UINT32)(py / (INT32)UI_CELL_H) : 0;

    if (cy < BODY_ROW_FIRST || cy > BODY_ROW_LAST) return TRUE;

    /* 우측 col 79 = 스크롤바.  drag_mode 로 후속 hover 가 텍스트 selection
     * 로 빠지지 않게 분기.  ▲/▼/트로프 = DRAG_REPEAT (계속 누르면 auto-repeat),
     * thumb = DRAG_THUMB (cursor 따라 위치 추적). */
    if (cx == UI_COLS - 1) {
        INT8 delta = 0, target = -1;
        if (cy == BODY_ROW_FIRST) {
            delta = -1;
        } else if (cy == BODY_ROW_LAST) {
            delta = +1;
        } else {
            UINT32 trough_h, thumb_h, thumb_off;
            scrollbar_thumb_info(&trough_h, &thumb_h, &thumb_off);
            UINT32 trough_top_row = BODY_ROW_FIRST + 1;
            UINT32 trough_row     = cy - trough_top_row;
            if (trough_row < thumb_off) {
                delta  = -(INT8)VIS_ROWS;
                target = (INT8)trough_row;
            } else if (trough_row >= thumb_off + thumb_h) {
                delta  = +(INT8)VIS_ROWS;
                target = (INT8)trough_row;
            } else {
                /* thumb 클릭 — 드래그 시작.  잡은 thumb 내 cell offset 보존. */
                hl_state.drag_mode = DRAG_THUMB;
                hl_state.scrollbar_drag_offset = (INT8)(trough_row - thumb_off);
                return TRUE;
            }
        }
        /* 즉시 1회 fire + auto-repeat 상태 셋업. */
        scroll_by_lines(delta);
        hl_state.drag_mode            = DRAG_REPEAT;
        hl_state.drag_repeat_delta    = delta;
        hl_state.drag_repeat_target   = target;
        hl_state.drag_repeat_throttle = 0;
        hl_state.drag_repeat_initial  = TRUE;
        return TRUE;
    }

    /* 본문 영역 — 텍스트 selection drag 시작. */
    UINT32 byte = byte_at_pos(px, py);
    hl_state.sel_anchor = byte;
    hl_state.sel_caret  = byte;
    hl_state.sel_active = TRUE;               /* collapsed = 캐럿 (불가시) */
    hl_state.drag_mode  = DRAG_TEXT;
    hl_state.drag_scroll_dir      = 0;
    hl_state.drag_scroll_throttle = 0;
    hl_state.dirty = TRUE;
    return TRUE;
}

/* 마우스 hover.  drag_mode 별로 분기:
 *   DRAG_THUMB → thumb 추적해 scroll_top 갱신
 *   DRAG_TEXT  → 텍스트 selection 확장 + body 밖 overflow 시 drag-scroll
 *   DRAG_INERT / DRAG_NONE → 무동작 (스크롤바 ▲/▼/트로프 클릭 후 또는 drag 없음)
 * 버튼 떼이면 모든 drag 종료. */
void ui_hostlog_handle_hover(INT32 px, INT32 py)
{
    /* Dropdown 열려있으면 hover 가 항목 highlight 이동 (drag 로직 앞에). */
    if (dd_is_open()) {
        INT32 idx = hit_test_dropdown(px, py);
        if (idx >= 0 && hl_state.dd_item_idx != (UINT8)idx) {
            hl_state.dd_item_idx = (UINT8)idx;
            hl_state.dirty = TRUE;
        }
        return;
    }

    if (!input_router_button_held(0)) {
        hl_state.drag_mode       = DRAG_NONE;
        hl_state.drag_scroll_dir = 0;
        return;
    }

    if (hl_state.drag_mode == DRAG_THUMB) {
        UINT32 trough_h, thumb_h, unused_off;
        scrollbar_thumb_info(&trough_h, &thumb_h, &unused_off);
        if (trough_h > thumb_h && v_count > VIS_ROWS) {
            UINT32 trough_top_row = BODY_ROW_FIRST + 1;
            INT32 cursor_row = py / (INT32)UI_CELL_H;
            INT32 trough_row = cursor_row - (INT32)trough_top_row;
            INT32 new_thumb_off = trough_row - (INT32)hl_state.scrollbar_drag_offset;
            if (new_thumb_off < 0) new_thumb_off = 0;
            INT32 max_thumb_off = (INT32)(trough_h - thumb_h);
            if (new_thumb_off > max_thumb_off) new_thumb_off = max_thumb_off;
            UINT32 max_scroll = v_count - VIS_ROWS;
            UINT32 new_top = ((UINT32)new_thumb_off * max_scroll)
                             / (trough_h - thumb_h);
            if (new_top != hl_state.scroll_top) {
                hl_state.scroll_top = new_top;
                hl_state.dirty = TRUE;
            }
        }
        return;
    }

    if (hl_state.drag_mode != DRAG_TEXT) return;     /* INERT / NONE → 무동작 */

    /* 텍스트 selection drag — body 밖 overflow 는 drag-scroll 방향 표시. */
    INT32 cy_signed = py / (INT32)UI_CELL_H;
    INT32 effective_py;

    if (cy_signed < (INT32)BODY_ROW_FIRST) {
        hl_state.drag_scroll_dir = -1;
        effective_py = (INT32)(BODY_ROW_FIRST * UI_CELL_H);
    } else if (cy_signed > (INT32)BODY_ROW_LAST) {
        hl_state.drag_scroll_dir = +1;
        effective_py = (INT32)(BODY_ROW_LAST * UI_CELL_H);
    } else {
        hl_state.drag_scroll_dir = 0;
        effective_py = py;
    }

    UINT32 byte = byte_at_pos(px, effective_py);
    if (byte == hl_state.sel_caret) return;
    hl_state.sel_caret  = byte;
    hl_state.sel_active = TRUE;               /* anchor==caret 이어도 캐럿 유지 */
    hl_state.dirty = TRUE;
}
