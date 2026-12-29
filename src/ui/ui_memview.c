/*
 * ui_memview.c — Memory Viewer Layer 3 풀스크린 (720×400).
 *
 * 레이아웃 (docs/host/DESIGN-HYPERVISOR-UI.md §App: Memory Viewer):
 *   Row 0       : 메뉴바 (E_dit / S_earch / V_iew, 우측 타이틀)
 *   Row 1       : 외곽 박스 상단 ╔═╗
 *   Rows 2..22  : 21 줄 × 16 byte = 336 byte 한 페이지 (상자 끝까지 채움
 *                 — 셀 커서 wire 후 ↓ 가 끝 행에서 자연스럽게 스크롤로
 *                 전이되려면 본문이 박스 한계까지 그려져야 시각적 일관성)
 *   Row 23      : 외곽 박스 하단 ╚═╝
 *   Row 24      : 핫키 스트립 (F1 / G / F3 / F5 / Tab / Alt-X)
 *
 * 골격 단계 — 진입 시 CS:IP 페이지로 시작, 스크롤 + Refresh.
 * Goto / Find / Tab 컬럼 토글은 후속.
 */

#include "ui/ui_memview.h"
#include "ui/ui_draw.h"
#include "ui/ui_palette.h"
#include "ui/layer3_chrome.h"
#include "ui/ui_modal.h"
#include "ui/ui_setup.h"
#include "ui/ui_toast.h"
#include "render/render_ctx.h"
#include "render/surface.h"
#include "driver/kbd_dev.h"
#include "tools/serial.h"
#include "vm.h"
#include "guest/command.h"   /* dc_note_write — SMC 스탬프 */

#include <efilib.h>

/* ================================================================== */
/* Layout                                                              */
/* ================================================================== */

/* 화면 폭/높이 = UI_COLS / UI_ROWS (ui_draw.h).  메뉴바/핫키 행은
 * LAYER3_MENUBAR_ROW / LAYER3_HOTKEY_ROW (layer3_chrome.h). */
#define BOX_TOP_ROW         1
#define BODY_ROW_FIRST      2
#define BODY_ROW_LAST       22
#define BOX_BOT_ROW         23
#define VIS_ROWS            (BODY_ROW_LAST - BODY_ROW_FIRST + 1)   /* 21 */
#define BYTES_PER_ROW       16
#define BYTES_PER_PAGE      (VIS_ROWS * BYTES_PER_ROW)             /* 336 */

#define BODY_X_FIRST        1
#define BODY_X_LAST         78
#define BODY_W              (BODY_X_LAST - BODY_X_FIRST + 1)       /* 78 */

/* "029E:0000  HH HH HH HH HH HH HH HH HH HH HH HH HH HH HH HH  ASCII16chars"
 *  9         11 13 16 19 22 25 28 31 34 37 40 43 46 49 52 55  58              *
 *
 * ADDR 영역 폭 = 9 cell ("XXXX:YYYY").  linear 모드는 8 char ("XXXXXXXX")
 * 라 좌측 1 cell 패딩으로 정렬.  HxD 정통 — `0x` 접두 없이 hex 만. */
#define ADDR_COL            (BODY_X_FIRST + 1)        /* col 2 (좌측 1 cell 패딩) */
#define ADDR_W              9
#define HEX_COL             (ADDR_COL + ADDR_W + 2)   /* col 13 */
#define HEX_W               (BYTES_PER_ROW * 3 - 1)   /* 47 cells */
#define ASCII_COL           (HEX_COL + HEX_W + 2)     /* col 62 */
#define ASCII_W             BYTES_PER_ROW             /* 16 */

/* ================================================================== */
/* State                                                               */
/* ================================================================== */

typedef enum {
    MV_MODE_REAL_16    = 0,
    MV_MODE_PROT_16    = 1,
    MV_MODE_PROT_32    = 2,
} mv_mode_t;

/* 셀 커서 focus 영역.  Tab 으로 hex ↔ ASCII 토글. */
typedef enum {
    MV_COL_HEX = 0,
    MV_COL_ASCII,
} mv_col_t;

static struct {
    BOOLEAN              dirty;
    ui_memview_exit_t    exit_request;

    /* viewport — page 의 첫 byte 의 linear address (guest physical). */
    UINT64               vp_linear;

    /* 16-bit 표기용 base segment.  진입 시 CS, Goto 시 재설정.  실제 메모리
     * 는 linear 로만 fetch — vp_seg 는 표시 형식 지정뿐. */
    UINT16               vp_seg;

    /* 모드 — 진입 시 vCPU 상태에서 결정, banner 표시용 (게스트 mode 의
     * 사실).  사용자 토글 무관. */
    mv_mode_t            mode;

    /* Address 표시 형식 — 진입 시 게스트 mode 따라 default (REAL_16 →
     * SEG_OFF, 그 외 → LINEAR), 이후 `M` 키로 토글.  banner 의 mode 는
     * 그대로 사실 표시. */
    BOOLEAN              addr_seg_off;

    /* 셀 커서 — 절대 GPA.  방향키 / Tab / Find hit / 셀 클릭으로 이동.
     * viewport 밖으로 나가면 cursor_ensure_visible 가 vp 자동 추종. */
    UINT64               cursor_linear;
    mv_col_t             cursor_col;

    /* Edit mode (F2 토글) — default OFF.  hex 영역에서 0-9/a-f 입력은 두
     * nibble 누적 후 byte commit + cursor advance.  ASCII 영역은 한 char =
     * 한 byte commit.  default 무영향 가드 — 모르고 누른 키가 게스트
     * 상태를 바꾸지 않게 명시적 진입 필요 (DESIGN-HYPERVISOR-UI.md
     * §디버거 posture A 의 예외). */
    BOOLEAN              edit_mode;
    BOOLEAN              edit_nibble_high;   /* hex: 다음 입력이 high nibble */

    /* Goto modal — 자체 그리기 (ui_modal_input 폐기).  hex digit 만 입력,
     * 현재 주소 prefill, fixed-width 필드.  seg:off 모드는 두 필드 (seg
     * idx 0, off idx 1), linear 모드는 한 필드 (linear idx 0, 8 char).
     * Tab 으로 필드 토글 (seg:off 모드만). */
    BOOLEAN              goto_active;
    BOOLEAN              goto_seg_off;       /* TRUE = 두 필드, FALSE = 한 필드 */
    UINT8                goto_field;         /* 0 = seg / linear, 1 = off (seg:off only) */
    char                 goto_buf[2][9];     /* [0]=seg(4)/linear(8), [1]=off(4) — null-term */
    UINT8                goto_len[2];
    UINT8                goto_cur[2];        /* insert cursor position (0..len) */
    UINT8                goto_max[2];        /* 4 또는 8 — 자리수 max */

    /* Find modal — 자체 그리기.  HEX/ASCII 두 모드 (Tab 토글), 진입 시
     * default = cursor 의 column.  검색은 cursor 다음 위치부터 forward
     * 또는 cursor 직전부터 backward 전체 RAM (wrap 안 함).
     *
     * Modal dismiss 후에도 last_buf 유지 — `n`/`N` 키로 modal 없이 같은
     * needle 의 다음/이전 hit 점프.  modal 재진입 시 last_buf prefill. */
    BOOLEAN              find_active;
    BOOLEAN              find_hex_mode;      /* TRUE = HEX, FALSE = ASCII */
    BOOLEAN              find_backward;      /* TRUE = backward 검색 */
    char                 find_buf[33];       /* 32 char max + null */
    UINT8                find_len;
    UINT8                find_cur;
    char                 find_last_buf[33];
    UINT8                find_last_len;
    BOOLEAN              find_last_hex_mode;

    /* Undo 스택 — 각 byte write 직전 (linear, old_value) 기록.  Ctrl+Z 시
     * 마지막 entry pop 후 RAM 복원 + cursor 점프.  스택 한도 도달 시
     * 가장 오래된 entry 부터 push-out (FIFO drop).  Setup utility 의
     * Discard 패턴과 동치 — Layer 3 진입 동안 vCPU 정지라 변경 시점
     * 다른 시스템 동작 X. */

    /* Dropdown 메뉴 — F10 또는 메뉴바 라벨 클릭으로 진입.  Cascade 없음.
     * 활성 시 keyboard / mouse 흡수, goto/find modal 과 상호배타. */
    UINT8                dd_state;       /* DD_CLOSED / DD_OPEN */
    UINT8                dd_menu_idx;    /* 0=Edit 1=Search 2=View */
    UINT8                dd_item_idx;    /* 현재 메뉴 안 선택 행 */

    /* 변경 있는 상태에서 Esc/우클릭으로 exit 시도 시 ui_modal_3way 띄우고
     * 이 플래그 set.  modal dismiss 후 tick 에서 button_idx 분기. */
    BOOLEAN              pending_exit_confirm;
} mv_state;

#define UNDO_MAX  4096

typedef struct {
    UINT64 linear;
    UINT8  old_value;
} undo_entry_t;

static undo_entry_t undo_stack[UNDO_MAX];
static UINT32       undo_count;

/* ================================================================== */
/* Snapshot helpers                                                    */
/* ================================================================== */

static mv_mode_t mode_of(UINT64 cr0, BOOLEAN cs_d_32)
{
    BOOLEAN pe = (cr0 & 1ULL) != 0;
    if (!pe)         return MV_MODE_REAL_16;
    if (cs_d_32)     return MV_MODE_PROT_32;
    return MV_MODE_PROT_16;
}

static void snap_init_viewport(void)
{
    if (!vcpu) {
        mv_state.vp_linear     = 0;
        mv_state.vp_seg        = 0;
        mv_state.mode          = MV_MODE_REAL_16;
        mv_state.addr_seg_off  = TRUE;
        mv_state.cursor_linear = 0;
        mv_state.cursor_col    = MV_COL_HEX;
        return;
    }

    vm_seg_t cs = vcpu_seg(vcpu, VM_SEG_CS);
    vm_seg_t ds = vcpu_seg(vcpu, VM_SEG_DS);
    UINT64 cr0  = vcpu_cr0(vcpu);
    /* Mode banner 는 코드 세그먼트 (CS) 의 D/B 로 결정 — 데이터 영역
     * 표시 형식과 무관하게 "현재 게스트가 어느 모드에서 도는가" 가
     * 사용자가 알고 싶은 정보. */
    BOOLEAN d32 = vm_seg_is_32bit(cs);

    mv_state.mode      = mode_of(cr0, d32);
    mv_state.addr_seg_off = (mv_state.mode == MV_MODE_REAL_16);
    /* 진입 viewport = DS:0 — hex 뷰어를 여는 일반적 동기는 코드 검사가
     * 아니라 데이터 / 메모리 구조 검사.  코드 영역 검사는 Execution State
     * 의 disasm 에서 이미 가능. */
    mv_state.vp_seg        = ds.selector;
    mv_state.vp_linear     = ds.base & ~(UINT64)0xF;
    mv_state.cursor_linear   = mv_state.vp_linear;
    mv_state.cursor_col      = MV_COL_HEX;
    mv_state.edit_mode       = FALSE;
    mv_state.edit_nibble_high = TRUE;
}

/* seg:off 표시용 segment 선택.  주어진 linear 가 vp_seg 의 64 KB 영역
 * 안이면 vp_seg 그대로 (사용자가 Goto seg:off 으로 명시한 segment 가
 * 그 영역 안 row 에 일관 표시).  밖이면 그 linear 의 자연 segment
 * (linear >> 4, 16-byte 정렬).
 *
 * row 별로 호출 — vp_seg 안의 row 와 밖의 row 가 한 화면에 같이 나오면
 * 각자 적합한 segment 로 표시되어, segment 경계 cross 시 위쪽 row 가
 * 같이 새 segment 로 끌려가지 않는다. */
static UINT16 seg_for(UINT64 linear)
{
    UINT64 base = (UINT64)mv_state.vp_seg << 4;
    if (linear >= base && linear < base + 0x10000ULL) return mv_state.vp_seg;
    return (UINT16)((linear >> 4) & 0xFFFFu);
}

/* Cursor 가 viewport 밖이면 viewport scroll — HexEdit 정통.  Cursor
 * 자체는 절대 GPA 이므로 viewport 만 따라간다. */
static void cursor_ensure_visible(void)
{
    UINT64 vp_end = mv_state.vp_linear + BYTES_PER_PAGE;
    if (mv_state.cursor_linear < mv_state.vp_linear) {
        mv_state.vp_linear = mv_state.cursor_linear & ~(UINT64)0xF;
    } else if (mv_state.cursor_linear >= vp_end) {
        UINT64 last_row_start = mv_state.cursor_linear & ~(UINT64)0xF;
        if (last_row_start >= (VIS_ROWS - 1) * BYTES_PER_ROW)
            mv_state.vp_linear = last_row_start
                               - (VIS_ROWS - 1) * BYTES_PER_ROW;
        else
            mv_state.vp_linear = 0;
    }
}

/* Cursor 이동 + clamp to RAM bounds + viewport follow.  Byte 가 바뀌므로
 * edit 진행 중인 nibble (high/low) 도 다음 byte 의 high 로 reset. */
static void cursor_move(INT64 delta)
{
    INT64 next = (INT64)mv_state.cursor_linear + delta;
    if (next < 0) next = 0;
    if ((UINT64)next >= g_guest_ram_size)
        next = (INT64)g_guest_ram_size - 1;
    mv_state.cursor_linear     = (UINT64)next;
    mv_state.edit_nibble_high  = TRUE;
    cursor_ensure_visible();
    mv_state.dirty = TRUE;
}

/* ================================================================== */
/* Guest memory read (per-page indirection via guest_pages[])          */
/* ================================================================== */

static UINT8 mv_read8(UINT64 gpa)
{
    UINTN idx = (UINTN)(gpa >> GUEST_PAGE_SHIFT);
    if (idx >= g_guest_num_pages) return 0;
    UINT8 *page = guest_pages[idx];
    if (!page) return 0;
    return page[gpa & 0xFFF];
}

/* PS/2 Set 1 scancode → ASCII (shift 적용, US layout).  ASCII 영역 edit
 * mode 입력용.  snapshot 의 naming_scancode_to_ascii 패턴 미러 — 향후
 * 추출 후보. */
static char mv_scancode_to_ascii(UINT16 key)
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

/* Edit mode write — guest RAM 직접.  미할당 페이지 / RAM 영역 밖이면 거부
 * (FALSE 반환).  Layer 3 진입 시 vCPU 가 정지 상태라 race 없음.
 *
 * 성공 시 old_value 를 undo 스택에 push (한도 도달 시 가장 오래된 entry
 * push-out — Setup 의 Discard 와 마찬가지로 "마지막 N 변경" 만 복원). */
static BOOLEAN mv_write8(UINT64 gpa, UINT8 value)
{
    if (gpa >= g_guest_ram_size) return FALSE;
    UINTN idx = (UINTN)(gpa >> GUEST_PAGE_SHIFT);
    if (idx >= g_guest_num_pages) return FALSE;
    UINT8 *page = guest_pages[idx];
    if (!page) return FALSE;

    UINT8 old = page[gpa & 0xFFF];
    if (undo_count < UNDO_MAX) {
        undo_stack[undo_count++] = (undo_entry_t){ gpa, old };
    } else {
        /* FIFO drop — 가장 오래된 entry 잃지만 최근 변경은 복원 가능. */
        for (UINT32 i = 1; i < UNDO_MAX; i++) undo_stack[i - 1] = undo_stack[i];
        undo_stack[UNDO_MAX - 1] = (undo_entry_t){ gpa, old };
    }
    page[gpa & 0xFFF] = value;
    /* ★SMC — 호스트 쓰기도 «쓰기» 다 (2026-09-17): 이 라인을 덮는 JIT 블록이 캐시에 살아 있으면
     *   스탬프가 안 올라 낡은 바이트로 돈다.  장치 DMA 와 같은 길(`dc_note_write`)로 알린다. */
    dc_note_write((UINT32)gpa, 1u);
    return TRUE;
}

/* forward decl — prompt_goto / goto_commit 가 사용 (hex_fixed 는 아래 정의). */
static UINT32 hex_fixed(UINT64 val, UINT32 digits, char *out);

/* hex digit char → 4-bit value.  invalid 면 -1. */
static INT32 hex_digit(UINT8 c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* hex digit scan code (PS/2 set 1, non-E0) → char.  invalid 면 0.
 * 항상 대문자 — edit mode 의 nibble 표시와 일관 (a 입력 = A 로 저장). */
static char hex_scancode_to_char(UINT16 key)
{
    if (KBD_KEY_IS_E0(key)) return 0;
    UINT8 sc = (UINT8)(key & 0xFF);
    BOOLEAN shift = kbd_dev_is_pressed(0x2A) || kbd_dev_is_pressed(0x36);
    if (sc >= 0x02 && sc <= 0x0A) {
        if (shift) return 0;          /* shift+숫자 = 특수 — hex 입력 X */
        return (char)('1' + (sc - 0x02));
    }
    if (sc == 0x0B) return shift ? 0 : '0';
    switch (sc) {
    case 0x1E: return 'A';
    case 0x30: return 'B';
    case 0x2E: return 'C';
    case 0x20: return 'D';
    case 0x12: return 'E';
    case 0x21: return 'F';
    default: return 0;
    }
}

/* 현재 cursor 위치를 buf 에 hex 로 prefill.  Cursor 끝에. */
static void prompt_goto(void)
{
    mv_state.goto_active   = TRUE;
    mv_state.goto_seg_off  = mv_state.addr_seg_off;
    mv_state.goto_field    = 0;

    if (mv_state.addr_seg_off) {
        UINT16 cur_seg = seg_for(mv_state.cursor_linear);
        UINT16 off = (UINT16)(mv_state.cursor_linear - ((UINT64)cur_seg << 4));
        hex_fixed(cur_seg, 4, mv_state.goto_buf[0]);
        mv_state.goto_buf[0][4] = 0;
        mv_state.goto_len[0] = 4;
        mv_state.goto_cur[0] = 4;
        mv_state.goto_max[0] = 4;

        hex_fixed(off, 4, mv_state.goto_buf[1]);
        mv_state.goto_buf[1][4] = 0;
        mv_state.goto_len[1] = 4;
        mv_state.goto_cur[1] = 4;
        mv_state.goto_max[1] = 4;
    } else {
        hex_fixed(mv_state.cursor_linear & 0xFFFFFFFFULL, 8, mv_state.goto_buf[0]);
        mv_state.goto_buf[0][8] = 0;
        mv_state.goto_len[0] = 8;
        mv_state.goto_cur[0] = 8;
        mv_state.goto_max[0] = 8;
        mv_state.goto_len[1] = mv_state.goto_cur[1] = 0;
        mv_state.goto_max[1] = 0;
        mv_state.goto_buf[1][0] = 0;
    }
    mv_state.dirty = TRUE;
}

/* Enter 시 입력값 → linear 계산 + cursor jump. */
static void goto_commit(void)
{
    UINT64 linear = 0;
    UINT16 seg = 0;
    BOOLEAN has_seg = FALSE;

    if (mv_state.goto_seg_off) {
        if (mv_state.goto_len[0] == 0 || mv_state.goto_len[1] == 0) {
            ui_toast_show("Goto: empty field");
            return;
        }
        UINT32 sv = 0, ov = 0;
        for (UINT32 i = 0; i < mv_state.goto_len[0]; i++)
            sv = (sv << 4) | (UINT32)hex_digit((UINT8)mv_state.goto_buf[0][i]);
        for (UINT32 i = 0; i < mv_state.goto_len[1]; i++)
            ov = (ov << 4) | (UINT32)hex_digit((UINT8)mv_state.goto_buf[1][i]);
        seg = (UINT16)sv;
        linear = ((UINT64)sv << 4) + ov;
        has_seg = TRUE;
    } else {
        if (mv_state.goto_len[0] == 0) {
            ui_toast_show("Goto: empty field");
            return;
        }
        UINT64 v = 0;
        for (UINT32 i = 0; i < mv_state.goto_len[0]; i++)
            v = (v << 4) | (UINT64)hex_digit((UINT8)mv_state.goto_buf[0][i]);
        linear = v;
    }

    if (linear >= g_guest_ram_size) {
        ui_toast_show("Goto: address beyond RAM");
        return;
    }

    mv_state.cursor_linear = linear;
    if (has_seg) mv_state.vp_seg = seg;
    mv_state.edit_nibble_high = TRUE;
    cursor_ensure_visible();
    mv_state.goto_active = FALSE;
    mv_state.dirty = TRUE;
}

static void goto_handle_key(UINT16 key)
{
    UINT8 f = mv_state.goto_field;

    if (KBD_KEY_IS_E0(key)) {
        UINT8 sc = (UINT8)(key & 0xFF);
        switch (sc) {
        case 0x4B:                                       /* ← */
            if (mv_state.goto_cur[f] > 0) {
                mv_state.goto_cur[f]--;
                mv_state.dirty = TRUE;
            } else if (mv_state.goto_seg_off && f == 1) {
                /* off 필드 좌측 끝 → seg 필드 우측 끝으로 */
                mv_state.goto_field = 0;
                mv_state.goto_cur[0] = mv_state.goto_len[0];
                mv_state.dirty = TRUE;
            }
            return;
        case 0x4D:                                       /* → */
            if (mv_state.goto_cur[f] < mv_state.goto_len[f]) {
                mv_state.goto_cur[f]++;
                mv_state.dirty = TRUE;
            } else if (mv_state.goto_seg_off && f == 0) {
                /* seg 필드 우측 끝 → off 필드 좌측 끝으로 */
                mv_state.goto_field = 1;
                mv_state.goto_cur[1] = 0;
                mv_state.dirty = TRUE;
            }
            return;
        case 0x47:                                       /* Home */
            mv_state.goto_cur[f] = 0;
            mv_state.dirty = TRUE;
            return;
        case 0x4F:                                       /* End */
            mv_state.goto_cur[f] = mv_state.goto_len[f];
            mv_state.dirty = TRUE;
            return;
        case 0x53:                                       /* Del */
            if (mv_state.goto_cur[f] < mv_state.goto_len[f]) {
                for (UINT8 i = mv_state.goto_cur[f]; i < mv_state.goto_len[f] - 1; i++)
                    mv_state.goto_buf[f][i] = mv_state.goto_buf[f][i + 1];
                mv_state.goto_len[f]--;
                mv_state.goto_buf[f][mv_state.goto_len[f]] = 0;
                mv_state.dirty = TRUE;
            }
            return;
        default: return;
        }
    }

    UINT8 sc = (UINT8)(key & 0xFF);
    if (sc == 0x01) {                                    /* Esc */
        mv_state.goto_active = FALSE;
        mv_state.dirty = TRUE;
        return;
    }
    if (sc == 0x1C) {                                    /* Enter */
        goto_commit();
        return;
    }
    if (sc == 0x0F && mv_state.goto_seg_off) {            /* Tab — field 토글 */
        mv_state.goto_field = (UINT8)(1 - mv_state.goto_field);
        mv_state.dirty = TRUE;
        return;
    }
    if (sc == 0x0E) {                                    /* Backspace */
        if (mv_state.goto_cur[f] > 0) {
            for (UINT8 i = mv_state.goto_cur[f] - 1; i < mv_state.goto_len[f] - 1; i++)
                mv_state.goto_buf[f][i] = mv_state.goto_buf[f][i + 1];
            mv_state.goto_len[f]--;
            mv_state.goto_cur[f]--;
            mv_state.goto_buf[f][mv_state.goto_len[f]] = 0;
            mv_state.dirty = TRUE;
        } else if (mv_state.goto_seg_off && f == 1) {
            mv_state.goto_field = 0;
            mv_state.goto_cur[0] = mv_state.goto_len[0];
            mv_state.dirty = TRUE;
        }
        return;
    }

    /* hex digit insert — fixed max width 초과면 무시. */
    char ch = hex_scancode_to_char(key);
    if (ch && mv_state.goto_len[f] < mv_state.goto_max[f]) {
        for (UINT8 i = mv_state.goto_len[f]; i > mv_state.goto_cur[f]; i--)
            mv_state.goto_buf[f][i] = mv_state.goto_buf[f][i - 1];
        mv_state.goto_buf[f][mv_state.goto_cur[f]] = ch;
        mv_state.goto_len[f]++;
        mv_state.goto_cur[f]++;
        mv_state.goto_buf[f][mv_state.goto_len[f]] = 0;
        /* 필드 full + seg 면 자동으로 off 로 advance (사용자 편의). */
        if (mv_state.goto_seg_off && f == 0 &&
            mv_state.goto_len[0] == mv_state.goto_max[0]) {
            mv_state.goto_field = 1;
            mv_state.goto_cur[1] = 0;
        }
        mv_state.dirty = TRUE;
    }
}

/* Ctrl+Z — 마지막 변경 복원.  Undo 스택 비면 no-op. */
static void undo_one(void)
{
    if (undo_count == 0) {
        ui_toast_show("Nothing to undo");
        return;
    }
    undo_entry_t e = undo_stack[--undo_count];
    /* mv_write8 의 push 우회 — 직접 복원 (undo 자체가 새 변경으로 잡히면
     * 무한 push-out). */
    UINTN idx = (UINTN)(e.linear >> GUEST_PAGE_SHIFT);
    if (idx < g_guest_num_pages) {
        UINT8 *page = guest_pages[idx];
        if (page) { page[e.linear & 0xFFF] = e.old_value; dc_note_write((UINT32)e.linear, 1u); }   /* ★SMC — 복원도 쓰기다 */
    }
    /* Cursor 를 복원 위치로 — 사용자가 "어디를 되돌렸는지" 즉시 인지. */
    mv_state.cursor_linear     = e.linear;
    mv_state.edit_nibble_high  = TRUE;
    cursor_ensure_visible();
    mv_state.dirty = TRUE;
}

/* ================================================================== */
/* Format helpers                                                      */
/* ================================================================== */

static UINT32 hex_fixed(UINT64 val, UINT32 digits, char *out)
{
    for (INT32 i = (INT32)digits - 1; i >= 0; i--) {
        UINT8 nib = (UINT8)((val >> (i * 4)) & 0xF);
        *out++ = nib < 10 ? '0' + nib : 'A' + nib - 10;
    }
    return digits;
}

/* ================================================================== */
/* Render — chrome                                                     */
/* ================================================================== */

static void draw_menubar(surface_t *s)
{
    layer3_topbar_begin(s);
    /* 3 main 메뉴 — 좌측 누적, gap 2 cell 통일.  E_dit (1..4), gap (5..6),
     * S_earch (7..12), gap (13..14), V_iew (15..18).  hit-test 동일 범위. */
    layer3_topbar_slot(s, 1,  "E", "dit");
    layer3_topbar_slot(s, 7,  "S", "earch");
    layer3_topbar_slot(s, 15, "V", "iew");
    /* Edit mode 가 활성이면 V_iew 끝(col 18) 다음 gap 3 후 col 22 부터
     * status 라벨.  메뉴 간격(2)보다 한 칸 넓혀 시각 그룹 구분.  빨강
     * 글자 + 메뉴바 기본 bg — 편집 영역의 빨강 invert (bg) 와 시각 충돌
     * 회피. */
    if (mv_state.edit_mode) {
        ui_draw_string(s, 22, LAYER3_MENUBAR_ROW, "[Edit Mode]",
                       CGA_LIGHT_RED, UI_PAL_TOPBAR_BG);
    }
    layer3_topbar_title(s, "Memory Viewer");
}

static void draw_outer_box(surface_t *s)
{
    layer3_body_box_full(s, BOX_TOP_ROW, BOX_BOT_ROW);
}

/* ================================================================== */
/* Find modal                                                          */
/* ================================================================== */

static void prompt_find(BOOLEAN backward)
{
    mv_state.find_active   = TRUE;
    mv_state.find_backward = backward;
    /* 마지막 검색 needle 있으면 prefill (mode 도 그대로) — 사용자 패턴: 같은
     * needle 의 backward 첫 검색이 자주.  없으면 default mode = cursor 컬럼. */
    if (mv_state.find_last_len > 0) {
        mv_state.find_hex_mode = mv_state.find_last_hex_mode;
        for (UINT8 i = 0; i < mv_state.find_last_len; i++)
            mv_state.find_buf[i] = mv_state.find_last_buf[i];
        mv_state.find_buf[mv_state.find_last_len] = 0;
        mv_state.find_len = mv_state.find_last_len;
        mv_state.find_cur = mv_state.find_last_len;
    } else {
        mv_state.find_hex_mode = (mv_state.cursor_col == MV_COL_HEX);
        mv_state.find_buf[0]   = 0;
        mv_state.find_len      = 0;
        mv_state.find_cur      = 0;
    }
    mv_state.dirty = TRUE;
}

/* HEX 모드 문자열을 byte 배열로.  성공 시 *out_n 채움 + TRUE. */
static BOOLEAN find_hex_to_bytes(UINT8 *out, UINT8 *out_n)
{
    UINT8 *p = (UINT8 *)mv_state.find_buf;
    UINT8 len = mv_state.find_len;
    UINT8 n = 0;
    /* 공백 skip 하면서 hex pair. */
    UINT8 i = 0;
    INT32 hi = -1;
    while (i < len) {
        UINT8 c = p[i++];
        if (c == ' ' || c == '\t') continue;
        INT32 d = hex_digit(c);
        if (d < 0) return FALSE;
        if (hi < 0) {
            hi = d;
        } else {
            out[n++] = (UINT8)((hi << 4) | d);
            hi = -1;
            if (n >= 16) break;
        }
    }
    if (hi >= 0) return FALSE;   /* 홀수 hex digit */
    if (n == 0)  return FALSE;
    *out_n = n;
    return TRUE;
}

/* Naive forward search.  start 부터 RAM 끝까지 needle 매치 검색.
 * 페이지 미할당이면 mv_read8 가 0 반환 — 0 byte 끼인 needle 만 매치 (드물). */
static BOOLEAN find_forward(UINT64 start, const UINT8 *needle, UINT32 nlen,
                            UINT64 *out_hit)
{
    if (nlen == 0 || start >= g_guest_ram_size) return FALSE;
    UINT64 end = g_guest_ram_size;
    if (end < nlen) return FALSE;
    UINT64 last = end - nlen;
    for (UINT64 i = start; i <= last; i++) {
        UINT32 m = 0;
        while (m < nlen && mv_read8(i + m) == needle[m]) m++;
        if (m == nlen) { *out_hit = i; return TRUE; }
    }
    return FALSE;
}

/* Backward 검색 — start (포함) 부터 0 까지 거꾸로 needle 매치 (needle 시작
 * 위치 기준).  start 가 cursor 면 cursor 자체는 포함 안 함 (caller 가
 * cursor - 1 전달). */
static BOOLEAN find_backward_search(INT64 start, const UINT8 *needle, UINT32 nlen,
                                    UINT64 *out_hit)
{
    if (nlen == 0 || start < 0) return FALSE;
    if ((UINT64)start + nlen > g_guest_ram_size)
        start = (INT64)g_guest_ram_size - (INT64)nlen;
    for (INT64 i = start; i >= 0; i--) {
        UINT32 m = 0;
        while (m < nlen && mv_read8((UINT64)i + m) == needle[m]) m++;
        if (m == nlen) { *out_hit = (UINT64)i; return TRUE; }
    }
    return FALSE;
}

/* 현재 find_buf 를 needle bytes 로 변환.  반환 = byte 길이, 0 이면 invalid. */
static UINT32 find_buf_to_needle(UINT8 *needle)
{
    if (mv_state.find_len == 0) return 0;
    UINT32 nlen = 0;
    if (mv_state.find_hex_mode) {
        UINT8 n = 0;
        if (!find_hex_to_bytes(needle, &n)) return 0;
        nlen = n;
    } else {
        for (UINT8 i = 0; i < mv_state.find_len && nlen < 32; i++)
            needle[nlen++] = (UINT8)mv_state.find_buf[i];
    }
    return nlen;
}

/* Modal dismiss + last_buf 저장 (성공 / 실패 무관 — 사용자가 입력한 needle 은
 * 다음 검색에 prefill).  다만 invalid hex 등은 저장 안 함. */
static void find_save_last(void)
{
    mv_state.find_last_len      = mv_state.find_len;
    mv_state.find_last_hex_mode = mv_state.find_hex_mode;
    for (UINT8 i = 0; i < mv_state.find_len; i++)
        mv_state.find_last_buf[i] = mv_state.find_buf[i];
    mv_state.find_last_buf[mv_state.find_len] = 0;
}

static void find_commit(void)
{
    UINT8 needle[32];
    UINT32 nlen = find_buf_to_needle(needle);
    if (nlen == 0) {
        if (mv_state.find_len == 0)
            ui_toast_show("Find: empty pattern");
        else if (mv_state.find_hex_mode)
            ui_toast_show("Find: invalid hex (odd digits or non-hex)");
        else
            ui_toast_show("Find: invalid pattern");
        return;
    }

    find_save_last();

    UINT64 hit;
    BOOLEAN ok;
    if (mv_state.find_backward) {
        INT64 start = (INT64)mv_state.cursor_linear - 1;
        ok = find_backward_search(start, needle, nlen, &hit);
    } else {
        ok = find_forward(mv_state.cursor_linear + 1, needle, nlen, &hit);
    }
    if (!ok) {
        ui_toast_show(mv_state.find_backward
                      ? "Find: not found (backward)"
                      : "Find: not found");
        return;
    }
    mv_state.cursor_linear = hit;
    mv_state.edit_nibble_high = TRUE;
    cursor_ensure_visible();
    mv_state.find_active = FALSE;
    mv_state.dirty = TRUE;
}

/* F1 — General Help.  Setup F1 / Host Log F1 / Exec F1 과 같은 컨셉-중심
 * 톤: 주소 형식 토글(M), Find needle 모드가 cursor 컬럼에 따라 hex/ASCII 로
 * 갈리는 규칙, read-only/F2 게이트, Ctrl+Z 안전망만 본문에.  키 목록은
 * 보텀바와 Edit/Search/View 드롭다운 shortcut 표시가 책임. */
static void show_help(void)
{
    static const char *const help_lines[] = {
        "",
        "Memory Viewer shows the running system's RAM",
        "as 16 bytes per row, with hex and ASCII columns.",
        "",
        "Use G to jump to a specific address.  Hit M",
        "to switch between segment:offset and linear",
        "display.  Tab moves the cursor between the",
        "hex and ASCII columns.",
        "",
        "Find (F3) searches forward from the cursor.",
        "The cursor's current column decides whether",
        "the needle is interpreted as hex bytes or",
        "ASCII text.",
        "",
        "Memory is read-only until you press F2.",
        "Edits apply at once; Ctrl+Z undoes them.",
    };
    ui_modal_info_lines("General Help", help_lines,
                        sizeof(help_lines) / sizeof(help_lines[0]),
                        UI_MODAL_LINES_LEFT);
    mv_state.dirty = TRUE;
}

/* `n` / `N` 키 — last_buf 있으면 modal 없이 next/prev hit.  없으면 modal
 * 진입 (해당 방향 mode). */
static void find_again(BOOLEAN backward)
{
    if (mv_state.find_last_len == 0) {
        prompt_find(backward);
        return;
    }

    /* last_buf → find_buf 로 임시 복사 후 needle 변환.  Modal 안 띄움. */
    mv_state.find_hex_mode = mv_state.find_last_hex_mode;
    mv_state.find_len      = mv_state.find_last_len;
    for (UINT8 i = 0; i < mv_state.find_last_len; i++)
        mv_state.find_buf[i] = mv_state.find_last_buf[i];
    mv_state.find_buf[mv_state.find_last_len] = 0;

    UINT8 needle[32];
    UINT32 nlen = find_buf_to_needle(needle);
    if (nlen == 0) {
        ui_toast_show("Find: last pattern invalid");
        return;
    }

    UINT64 hit;
    BOOLEAN ok;
    if (backward) {
        INT64 start = (INT64)mv_state.cursor_linear - 1;
        ok = find_backward_search(start, needle, nlen, &hit);
    } else {
        ok = find_forward(mv_state.cursor_linear + 1, needle, nlen, &hit);
    }
    if (!ok) {
        ui_toast_show(backward
                      ? "Find: not found (backward)"
                      : "Find: not found");
        return;
    }
    mv_state.cursor_linear = hit;
    mv_state.edit_nibble_high = TRUE;
    cursor_ensure_visible();
    mv_state.dirty = TRUE;
}

static void find_handle_key(UINT16 key)
{
    if (KBD_KEY_IS_E0(key)) {
        UINT8 sc = (UINT8)(key & 0xFF);
        switch (sc) {
        case 0x4B:                                       /* ← */
            if (mv_state.find_cur > 0) { mv_state.find_cur--; mv_state.dirty = TRUE; }
            return;
        case 0x4D:                                       /* → */
            if (mv_state.find_cur < mv_state.find_len) { mv_state.find_cur++; mv_state.dirty = TRUE; }
            return;
        case 0x47: mv_state.find_cur = 0;                       mv_state.dirty = TRUE; return; /* Home */
        case 0x4F: mv_state.find_cur = mv_state.find_len;       mv_state.dirty = TRUE; return; /* End */
        case 0x53:                                       /* Del */
            if (mv_state.find_cur < mv_state.find_len) {
                for (UINT8 i = mv_state.find_cur; i < mv_state.find_len - 1; i++)
                    mv_state.find_buf[i] = mv_state.find_buf[i + 1];
                mv_state.find_len--;
                mv_state.find_buf[mv_state.find_len] = 0;
                mv_state.dirty = TRUE;
            }
            return;
        default: return;
        }
    }

    UINT8 sc = (UINT8)(key & 0xFF);
    if (sc == 0x01) {                                    /* Esc */
        mv_state.find_active = FALSE;
        mv_state.dirty = TRUE;
        return;
    }
    if (sc == 0x1C) {                                    /* Enter */
        find_commit();
        return;
    }
    if (sc == 0x0F) {                                    /* Tab — mode 토글 */
        mv_state.find_hex_mode = !mv_state.find_hex_mode;
        mv_state.find_buf[0] = 0;
        mv_state.find_len = mv_state.find_cur = 0;
        mv_state.dirty = TRUE;
        return;
    }
    if (sc == 0x0E) {                                    /* Backspace */
        if (mv_state.find_cur > 0) {
            for (UINT8 i = mv_state.find_cur - 1; i < mv_state.find_len - 1; i++)
                mv_state.find_buf[i] = mv_state.find_buf[i + 1];
            mv_state.find_len--;
            mv_state.find_cur--;
            mv_state.find_buf[mv_state.find_len] = 0;
            mv_state.dirty = TRUE;
        }
        return;
    }

    /* Char 입력 — HEX 모드는 hex digit + space, ASCII 는 printable. */
    char ch = 0;
    if (mv_state.find_hex_mode) {
        ch = hex_scancode_to_char(key);
        if (!ch && sc == 0x39) ch = ' ';     /* hex 시각 구분용 space 허용 */
    } else {
        ch = mv_scancode_to_ascii(key);
        if (ch && (UINT8)ch < 0x20) ch = 0;  /* printable 만 */
    }
    if (ch && mv_state.find_len < sizeof(mv_state.find_buf) - 1) {
        for (UINT8 i = mv_state.find_len; i > mv_state.find_cur; i--)
            mv_state.find_buf[i] = mv_state.find_buf[i - 1];
        mv_state.find_buf[mv_state.find_cur] = ch;
        mv_state.find_len++;
        mv_state.find_cur++;
        mv_state.find_buf[mv_state.find_len] = 0;
        mv_state.dirty = TRUE;
    }
}

/* ================================================================== */
/* Dropdown 메뉴 (Edit / Search / View)                                */
/* ================================================================== */
/* F10 또는 메뉴바 라벨 클릭으로 진입.  Cascade 없음.  활성 시 keyboard
 * 와 mouse 모두 흡수, goto/find modal 과는 상호배타.  snapshot 의 dd_*
 * 패턴 미러 (cascade 제거 + main 메뉴 다중). */

#define DD_CLOSED  0
#define DD_OPEN    1

typedef enum {
    DD_ACTION = 0,
    DD_SEPARATOR,
} dd_kind_t;

typedef struct {
    dd_kind_t    kind;
    const char  *label;
    const char  *label_alt;          /* NULL 가능 — 동적 라벨 (is_alt true 시) */
    BOOLEAN    (*is_alt)(void);      /* NULL 또는 false 면 label, 아니면 label_alt */
    const char  *shortcut;           /* NULL 가능 */
    void       (*on_activate)(void);
} dd_item_t;

typedef struct {
    const dd_item_t *items;
    UINT8            n_items;
    UINT32           label_col;      /* menubar 라벨 시작 col (박스 좌상단 정렬) */
} dd_menu_t;

/* Action wrappers — 기존 핸들러 호출. */
static void dd_act_edit_toggle(void)
{
    mv_state.edit_mode = !mv_state.edit_mode;
    mv_state.edit_nibble_high = TRUE;
    mv_state.dirty = TRUE;
}

static void dd_act_undo(void) { undo_one(); }

/* Undo 스택 전부 reverse pop — Discard All 메뉴와 exit-confirm Discard
 * 분기 둘 다 사용. */
static void discard_all_edits(void)
{
    while (undo_count > 0) {
        undo_entry_t e = undo_stack[--undo_count];
        UINTN idx = (UINTN)(e.linear >> GUEST_PAGE_SHIFT);
        if (idx < g_guest_num_pages) {
            UINT8 *page = guest_pages[idx];
            if (page) page[e.linear & 0xFFF] = e.old_value;
        }
    }
}

static void dd_act_discard_all(void)
{
    if (undo_count == 0) {
        ui_toast_show("Nothing to discard");
        return;
    }
    discard_all_edits();
    mv_state.edit_nibble_high = TRUE;
    mv_state.dirty = TRUE;
    ui_toast_show("All edits discarded");
}

static void dd_act_find_fwd(void)  { prompt_find(FALSE); }
static void dd_act_find_bwd(void)  { prompt_find(TRUE);  }
static void dd_act_find_next(void) { find_again(FALSE);  }
static void dd_act_find_prev(void) { find_again(TRUE);   }
static void dd_act_goto(void)      { prompt_goto();      }

static void dd_act_toggle_col(void)
{
    mv_state.cursor_col = (mv_state.cursor_col == MV_COL_HEX)
                            ? MV_COL_ASCII : MV_COL_HEX;
    mv_state.edit_nibble_high = TRUE;
    mv_state.dirty = TRUE;
}

static void dd_act_toggle_addr(void)
{
    mv_state.addr_seg_off = !mv_state.addr_seg_off;
    mv_state.dirty = TRUE;
}

static BOOLEAN view_col_alt(void)  { return mv_state.cursor_col == MV_COL_ASCII; }
static BOOLEAN view_addr_alt(void) { return !mv_state.addr_seg_off; }

static const dd_item_t edit_items[] = {
    { DD_ACTION,    "Edit Mode",   NULL, NULL, "F2",     dd_act_edit_toggle },
    { DD_ACTION,    "Undo",        NULL, NULL, "Ctrl+Z", dd_act_undo        },
    { DD_SEPARATOR, NULL,          NULL, NULL, NULL,     NULL               },
    { DD_ACTION,    "Discard All", NULL, NULL, NULL,     dd_act_discard_all },
};

static const dd_item_t search_items[] = {
    { DD_ACTION,    "Find",          NULL, NULL, "F3",       dd_act_find_fwd  },
    { DD_ACTION,    "Find Backward", NULL, NULL, "Shift+F3", dd_act_find_bwd  },
    { DD_SEPARATOR, NULL,            NULL, NULL, NULL,       NULL             },
    { DD_ACTION,    "Find Next",     NULL, NULL, "N",        dd_act_find_next },
    { DD_ACTION,    "Find Previous", NULL, NULL, "Shift+N",  dd_act_find_prev },
    { DD_SEPARATOR, NULL,            NULL, NULL, NULL,       NULL             },
    { DD_ACTION,    "Goto",          NULL, NULL, "G",        dd_act_goto      },
};

/* View 항목은 동적 라벨 — 현재 모드와 반대 모드로 가는 동작을 라벨에 그대로
 * 적어 클릭 결과를 즉시 이해.  label = default (앱 진입 첫 상태 기준),
 * label_alt = 반대.  is_alt() 가 true 일 때 label_alt 로 표시. */
static const dd_item_t view_items[] = {
    { DD_ACTION, "Switch to ASCII Column", "Switch to HEX Column",
      view_col_alt,  "Tab", dd_act_toggle_col  },
    { DD_ACTION, "Switch to Linear",       "Switch to Seg:Off",
      view_addr_alt, "M",   dd_act_toggle_addr },
};

#define DD_N_MAIN 3
static const dd_menu_t dd_main[DD_N_MAIN] = {
    { edit_items,   4, 1  },
    { search_items, 7, 7  },
    { view_items,   2, 15 },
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
        /* 동적 라벨 — default / alt 중 긴 쪽 길이로 박스 폭 고정 (런타임에
         * 흔들리지 않게). */
        UINT32 ll = dd_strlen(it->label);
        if (it->label_alt) {
            UINT32 la = dd_strlen(it->label_alt);
            if (la > ll) ll = la;
        }
        if (ll > max_label) max_label = ll;
        UINT32 rl = it->shortcut ? dd_strlen(it->shortcut) : 0;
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

static BOOLEAN dd_is_open(void) { return mv_state.dd_state == DD_OPEN; }

static void dd_open(UINT8 menu_idx)
{
    if (menu_idx >= DD_N_MAIN) return;
    mv_state.dd_state    = DD_OPEN;
    mv_state.dd_menu_idx = menu_idx;
    mv_state.dd_item_idx = dd_first_selectable(&dd_main[menu_idx]);
    mv_state.dirty = TRUE;
}

static void dd_close(void)
{
    mv_state.dd_state = DD_CLOSED;
    mv_state.dirty = TRUE;
}

static void dd_move(INT32 delta)
{
    const dd_menu_t *menu = &dd_main[mv_state.dd_menu_idx];
    INT32 n = menu->n_items;
    INT32 i = mv_state.dd_item_idx;
    while (1) {
        i += delta;
        if (i < 0 || i >= n) return;
        if (menu->items[i].kind == DD_SEPARATOR) continue;
        mv_state.dd_item_idx = (UINT8)i;
        mv_state.dirty = TRUE;
        return;
    }
}

static void dd_switch_menu(UINT8 dst)
{
    if (dst >= DD_N_MAIN) return;
    mv_state.dd_menu_idx = dst;
    mv_state.dd_item_idx = dd_first_selectable(&dd_main[dst]);
    mv_state.dirty = TRUE;
}

static void dd_activate_current(void)
{
    const dd_menu_t *menu = &dd_main[mv_state.dd_menu_idx];
    const dd_item_t *it = &menu->items[mv_state.dd_item_idx];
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
            if (mv_state.dd_menu_idx > 0)
                dd_switch_menu(mv_state.dd_menu_idx - 1);
            return;
        case 0x4D:                                                   /* → */
            if (mv_state.dd_menu_idx + 1 < DD_N_MAIN)
                dd_switch_menu(mv_state.dd_menu_idx + 1);
            return;
        case 0x47: {                                                 /* Home */
            const dd_menu_t *m = &dd_main[mv_state.dd_menu_idx];
            mv_state.dd_item_idx = dd_first_selectable(m);
            mv_state.dirty = TRUE;
            return;
        }
        case 0x4F: {                                                 /* End */
            const dd_menu_t *m = &dd_main[mv_state.dd_menu_idx];
            mv_state.dd_item_idx = dd_last_selectable(m);
            mv_state.dirty = TRUE;
            return;
        }
        default: return;
        }
    }
    UINT8 sc = (UINT8)(key & 0xFF);
    if (sc == 0x01) { dd_close();             return; }              /* Esc */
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

    /* 본체 */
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
        const char *lbl = it->label;
        if (it->is_alt && it->is_alt() && it->label_alt) lbl = it->label_alt;
        ui_draw_string(s, box_x + 2, row, lbl, fg, bg);
        if (it->shortcut) {
            UINT32 sl = dd_strlen(it->shortcut);
            ui_draw_string(s, box_x + w - 2 - sl, row, it->shortcut, fg, bg);
        }
    }
}

static void draw_dropdowns(surface_t *s)
{
    if (!dd_is_open()) return;
    const dd_menu_t *m = &dd_main[mv_state.dd_menu_idx];
    UINT32 box_y = LAYER3_MENUBAR_ROW + 1;
    dd_draw_menu(s, m, m->label_col, box_y, mv_state.dd_item_idx);
}

/* 메뉴바 라벨 hit-test — (px,py) 가 어느 main 라벨 영역이면 그 idx, 아니면 0xFF.
 *   Edit  col 1..4, Search col 7..12, View col 15..18. */
static UINT8 hit_test_menubar(INT32 px, INT32 py)
{
    INT32 y0 = (INT32)(LAYER3_MENUBAR_ROW * UI_CELL_H);
    INT32 y1 = y0 + (INT32)UI_CELL_H;
    if (py < y0 || py >= y1 || px < 0) return 0xFF;
    INT32 cx = px / (INT32)UI_CELL_W;
    if (cx >= 1  && cx <= 4)  return 0;
    if (cx >= 7  && cx <= 12) return 1;
    if (cx >= 15 && cx <= 18) return 2;
    return 0xFF;
}

/* dropdown 박스 내 항목 hit-test — 활성 박스 안 행 idx, 또는 -1. */
static INT32 hit_test_dropdown(INT32 px, INT32 py)
{
    if (!dd_is_open()) return -1;
    const dd_menu_t *m = &dd_main[mv_state.dd_menu_idx];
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
/* Goto modal                                                          */
/* ================================================================== */

/* Goto modal — 자체 chrome (snapshot draw_modal_chrome 패턴 미러).
 * 40 cell × 8 row 박스 가운데.  Address 모드 따라 1 또는 2 hex 입력 필드.
 * 레이아웃 (snapshot naming modal 과 같은 spacing):
 *   row 1  타이틀
 *   row 2  (빈)
 *   row 3  prompt 라벨
 *   row 4  입력 필드 (라벨에 붙음)
 *   row 5  (빈)
 *   row 6  하단 힌트 */
#define GOTO_BOX_W   40
#define GOTO_BOX_H   8

static void draw_goto_modal_chrome(surface_t *s, UINT32 *out_box_x, UINT32 *out_box_y)
{
    UINT32 box_x = (UI_COLS - GOTO_BOX_W) / 2;
    UINT32 box_y = (UI_ROWS - GOTO_BOX_H) / 2;

    /* 그림자. */
    ui_fill_rect(s, (box_x + 1) * UI_CELL_W, (box_y + GOTO_BOX_H) * UI_CELL_H,
                 GOTO_BOX_W * UI_CELL_W, UI_CELL_H, CGA_DARK_GRAY);
    ui_fill_rect(s, (box_x + GOTO_BOX_W) * UI_CELL_W, (box_y + 1) * UI_CELL_H,
                 UI_CELL_W, GOTO_BOX_H * UI_CELL_H, CGA_DARK_GRAY);

    /* 본체 + 더블라인 frame. */
    ui_fill_rect(s, box_x * UI_CELL_W, box_y * UI_CELL_H,
                 GOTO_BOX_W * UI_CELL_W, GOTO_BOX_H * UI_CELL_H, UI_PAL_BODY_BG);
    UINT32 px_l = box_x * UI_CELL_W;
    UINT32 px_r = (box_x + GOTO_BOX_W - 1) * UI_CELL_W;
    UINT32 py_t = box_y * UI_CELL_H;
    UINT32 py_b = (box_y + GOTO_BOX_H - 1) * UI_CELL_H;
    ui_draw_char(s, px_l, py_t, 0xC9, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    ui_draw_char(s, px_r, py_t, 0xBB, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    ui_draw_char(s, px_l, py_b, 0xC8, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    ui_draw_char(s, px_r, py_b, 0xBC, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    for (UINT32 c = 1; c < GOTO_BOX_W - 1; c++) {
        ui_draw_char(s, (box_x + c) * UI_CELL_W, py_t, 0xCD, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
        ui_draw_char(s, (box_x + c) * UI_CELL_W, py_b, 0xCD, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    }
    for (UINT32 r = 1; r < GOTO_BOX_H - 1; r++) {
        ui_draw_char(s, px_l, (box_y + r) * UI_CELL_H, 0xBA, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
        ui_draw_char(s, px_r, (box_y + r) * UI_CELL_H, 0xBA, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    }

    /* 타이틀 */
    const char *title = "Goto Address";
    UINT32 tlen = ui_strwidth_cells(title);
    UINT32 tx   = box_x + (GOTO_BOX_W - tlen) / 2;
    ui_draw_string(s, tx, box_y + 1, title, UI_PAL_BODY_ACCENT, UI_PAL_BODY_BG);

    /* 하단 힌트 */
    const char *hint = "Enter to go, Esc to cancel";
    UINT32 hlen = ui_strwidth_cells(hint);
    UINT32 hx   = box_x + (GOTO_BOX_W - hlen) / 2;
    ui_draw_string(s, hx, box_y + GOTO_BOX_H - 2, hint,
                   UI_PAL_BODY_DIM, UI_PAL_BODY_BG);

    *out_box_x = box_x;
    *out_box_y = box_y;
}

static void draw_goto_field(surface_t *s, UINT32 fx, UINT32 fy, UINT32 fw,
                            UINT8 idx, BOOLEAN focused)
{
    /* 회색 띠 + 검정 글자, focus 시 cursor 자리만 반전 (snapshot naming 패턴). */
    ui_fill_rect(s, fx * UI_CELL_W, fy * UI_CELL_H,
                 fw * UI_CELL_W, UI_CELL_H, CGA_LIGHT_GRAY);

    UINT32 max = mv_state.goto_max[idx];
    UINT32 text_x = fx + (fw - max) / 2;     /* 가운데 정렬 */
    UINT32 len   = mv_state.goto_len[idx];
    UINT32 cur   = mv_state.goto_cur[idx];

    for (UINT32 i = 0; i < max; i++) {
        UINT8 ch = (i < len) ? (UINT8)mv_state.goto_buf[idx][i] : ' ';
        BOOLEAN at_cursor = focused && (i == cur);
        UINT32 fg = at_cursor ? CGA_LIGHT_GRAY : CGA_BLACK;
        UINT32 bg = at_cursor ? CGA_BLACK      : CGA_LIGHT_GRAY;
        ui_draw_char(s, (text_x + i) * UI_CELL_W, fy * UI_CELL_H, ch, fg, bg);
    }
    /* Cursor 가 끝 (= max) 이면 visible 공간 없음 — 자리 부족.  여기선 max
     * 도달 시 입력 거부라 cur > len 불가 (= max 일 때 입력 차단), 위 loop
     * 의 i == cur 가 자연스럽게 표시. */
}

static void draw_goto_modal(surface_t *s)
{
    if (!mv_state.goto_active) return;

    UINT32 box_x, box_y;
    draw_goto_modal_chrome(s, &box_x, &box_y);

    /* row 3: prompt 라벨. */
    const char *prompt = mv_state.goto_seg_off
                       ? "Enter address (seg:off):"
                       : "Enter linear address:";
    UINT32 plen = ui_strwidth_cells(prompt);
    UINT32 px = box_x + (GOTO_BOX_W - plen) / 2;
    ui_draw_string(s, px, box_y + 3, prompt, UI_PAL_BODY_TEXT, UI_PAL_BODY_BG);

    /* row 4: 입력 필드 (라벨 바로 아래). */
    UINT32 fy = box_y + 4;
    if (mv_state.goto_seg_off) {
        /* 두 필드: [SEG] : [OFF].  각 8 cell 폭, 가운데 ":" 1 cell, 좌우 패딩. */
        UINT32 field_w = 8;
        UINT32 total_w = field_w + 3 + field_w;   /* "[8] : [8]" = 19 cell */
        UINT32 left_x  = box_x + (GOTO_BOX_W - total_w) / 2;
        UINT32 right_x = left_x + field_w + 3;
        draw_goto_field(s, left_x, fy, field_w, 0, mv_state.goto_field == 0);
        ui_draw_string(s, left_x + field_w + 1, fy, ":",
                       UI_PAL_BODY_TEXT, UI_PAL_BODY_BG);
        draw_goto_field(s, right_x, fy, field_w, 1, mv_state.goto_field == 1);
    } else {
        /* 한 필드: linear 12 cell 폭. */
        UINT32 field_w = 12;
        UINT32 fx = box_x + (GOTO_BOX_W - field_w) / 2;
        draw_goto_field(s, fx, fy, field_w, 0, TRUE);
    }
}

/* ================================================================== */
/* Find modal — draw                                                   */
/* ================================================================== */

#define FIND_BOX_W   48
#define FIND_BOX_H   8

static void draw_find_modal(surface_t *s)
{
    if (!mv_state.find_active) return;

    UINT32 box_x = (UI_COLS - FIND_BOX_W) / 2;
    UINT32 box_y = (UI_ROWS - FIND_BOX_H) / 2;

    /* 그림자 + 본체 + 더블라인 frame — Goto modal 패턴 동일. */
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

    const char *title = mv_state.find_backward ? "Find Backward" : "Find";
    UINT32 tlen = ui_strwidth_cells(title);
    UINT32 tx   = box_x + (FIND_BOX_W - tlen) / 2;
    ui_draw_string(s, tx, box_y + 1, title, UI_PAL_BODY_ACCENT, UI_PAL_BODY_BG);

    /* row 3: prompt (mode 명시). */
    const char *prompt = mv_state.find_hex_mode
                       ? "Find hex bytes:" : "Find ASCII text:";
    UINT32 plen = ui_strwidth_cells(prompt);
    UINT32 ppx = box_x + (FIND_BOX_W - plen) / 2;
    ui_draw_string(s, ppx, box_y + 3, prompt, UI_PAL_BODY_TEXT, UI_PAL_BODY_BG);

    /* row 4: 입력 필드 — 36 cell 폭 회색 띠.  cursor 자리 반전. */
    UINT32 field_w = FIND_BOX_W - 4;
    UINT32 field_x = box_x + 2;
    UINT32 field_y = box_y + 4;
    ui_fill_rect(s, field_x * UI_CELL_W, field_y * UI_CELL_H,
                 field_w * UI_CELL_W, UI_CELL_H, CGA_LIGHT_GRAY);

    UINT32 text_x   = field_x + 1;
    UINT32 text_cap = field_w - 2;
    UINT32 drawn = 0;
    for (UINT32 i = 0; i < mv_state.find_len && drawn < text_cap; i++, drawn++) {
        BOOLEAN at_cursor = (i == mv_state.find_cur);
        UINT32 fg = at_cursor ? CGA_LIGHT_GRAY : CGA_BLACK;
        UINT32 bg = at_cursor ? CGA_BLACK      : CGA_LIGHT_GRAY;
        ui_draw_char(s, (text_x + drawn) * UI_CELL_W, field_y * UI_CELL_H,
                     (UINT8)mv_state.find_buf[i], fg, bg);
    }
    if (mv_state.find_cur == mv_state.find_len && drawn < text_cap) {
        ui_draw_char(s, (text_x + drawn) * UI_CELL_W, field_y * UI_CELL_H,
                     ' ', CGA_LIGHT_GRAY, CGA_BLACK);
    }

    /* row 6: hint. */
    const char *hint = "Tab switch mode  Enter find  Esc cancel";
    UINT32 hlen = ui_strwidth_cells(hint);
    UINT32 hx   = box_x + (FIND_BOX_W - hlen) / 2;
    ui_draw_string(s, hx, box_y + FIND_BOX_H - 2, hint,
                   UI_PAL_BODY_DIM, UI_PAL_BODY_BG);
}

static void draw_hotkey_strip(surface_t *s)
{
    layer3_botbar_begin(s);
    /* snapshot/screenshot 와 동일한 좌측 컨벤션: F1 Help → F10 Menu. */
    layer3_botbar_slot(s, 1,  "F1",  "Help");
    layer3_botbar_slot(s, 10, "F10", "Menu");
    layer3_botbar_slot(s, 20, "G",   "Goto");
    layer3_botbar_slot(s, 28, "F3",  "Find");
    layer3_botbar_slot(s, 37, "F2",  "Edit");
    layer3_botbar_slot(s, 46, "Tab", "Hex/Asc");
    layer3_botbar_esc_exit(s);
    /* M (Seg/Lin) 은 메뉴 View → Toggle Address Format 로 발견.  자주
     * 누르는 토글이 아니라 strip 칸 양보. */
}

/* ================================================================== */
/* Render — header + content                                           */
/* ================================================================== */

static void draw_one_row(surface_t *s, UINT32 row, UINT64 row_linear)
{
    BOOLEAN seg_off = mv_state.addr_seg_off;

    /* 행 클리어 */
    ui_fill_rect(s, BODY_X_FIRST * UI_CELL_W, row * UI_CELL_H,
                 BODY_W * UI_CELL_W, UI_CELL_H, UI_PAL_BODY_BG);

    /* Address — seg:off (9 char) 또는 linear hex (8 char).  linear 모드는
     * seg:off 보다 1 char 짧지만 좌측 정렬 유지 — 자리는 우측 빈 cell 로.
     * seg_for(row_linear) 가 vp_seg 영역 안이면 vp_seg, 밖이면 row 자연
     * segment — segment 경계 cross 시 위쪽 row 가 같이 끌려가지 않음. */
    char addr_buf[12];
    UINT32 alen;
    if (seg_off) {
        UINT16 row_seg = seg_for(row_linear);
        alen  = hex_fixed(row_seg, 4, addr_buf);
        addr_buf[alen++] = ':';
        UINT16 off = (UINT16)(row_linear - ((UINT64)row_seg << 4));
        alen += hex_fixed(off, 4, addr_buf + alen);
    } else {
        alen = hex_fixed(row_linear & 0xFFFFFFFFULL, 8, addr_buf);
    }
    addr_buf[alen] = 0;
    ui_draw_string(s, ADDR_COL, row, addr_buf,
                   UI_PAL_BODY_DIM, UI_PAL_BODY_BG);

    /* Hex — 16 byte.  Cursor 가 이 행 안이면 해당 byte invert (focus 진한,
     * non-focus 약한 톤).  Tab 으로 focus 토글. */
    UINT8 bytes[BYTES_PER_ROW];
    for (UINT32 b = 0; b < BYTES_PER_ROW; b++) {
        bytes[b] = mv_read8(row_linear + b);
    }
    BOOLEAN cur_in_row = (mv_state.cursor_linear >= row_linear &&
                          mv_state.cursor_linear < row_linear + BYTES_PER_ROW);
    UINT32  cur_b      = cur_in_row
                       ? (UINT32)(mv_state.cursor_linear - row_linear) : 0;
    BOOLEAN focus_hex   = (mv_state.cursor_col == MV_COL_HEX);

    /* Cursor 색: edit mode = 빨강 invert (CGA_LIGHT_RED bg + 흰 fg) — 모드
     * 가 살아있음을 항상 시각으로 보여줌.  read-only = cyan invert. */
    UINT32 focus_fg = mv_state.edit_mode ? CGA_WHITE        : UI_PAL_SELECT_TEXT;
    UINT32 focus_bg = mv_state.edit_mode ? CGA_LIGHT_RED    : UI_PAL_SELECT_BG;

    for (UINT32 b = 0; b < BYTES_PER_ROW; b++) {
        char hb[3];
        hex_fixed(bytes[b], 2, hb);
        hb[2] = 0;
        UINT32 fg = UI_PAL_BODY_TEXT;
        UINT32 bg = UI_PAL_BODY_BG;
        if (cur_in_row && b == cur_b) {
            if (focus_hex) { fg = focus_fg;            bg = focus_bg; }
            else            { fg = CGA_BLACK;          bg = CGA_LIGHT_GRAY; }
        }
        ui_draw_string(s, HEX_COL + b * 3, row, hb, fg, bg);
    }

    /* ASCII — printable 만 그대로, 그 외는 '.' */
    for (UINT32 b = 0; b < BYTES_PER_ROW; b++) {
        UINT8 ch = bytes[b];
        if (ch < 0x20 || ch >= 0x7F) ch = '.';
        UINT32 fg = UI_PAL_BODY_TEXT;
        UINT32 bg = UI_PAL_BODY_BG;
        if (cur_in_row && b == cur_b) {
            if (!focus_hex) { fg = focus_fg;            bg = focus_bg; }
            else             { fg = CGA_BLACK;          bg = CGA_LIGHT_GRAY; }
        }
        ui_draw_char(s, (ASCII_COL + b) * UI_CELL_W, row * UI_CELL_H,
                     ch, fg, bg);
    }
}

static void draw_content(surface_t *s)
{
    /* Body 행들 */
    for (UINT32 i = 0; i < VIS_ROWS; i++) {
        UINT32 row = BODY_ROW_FIRST + i;
        UINT64 lin = mv_state.vp_linear + i * BYTES_PER_ROW;
        draw_one_row(s, row, lin);
    }
    /* Padding rows (21..22) — 외곽색만 (이미 draw_outer_box 가 채움). */
}

/* ================================================================== */
/* Render — entry                                                      */
/* ================================================================== */

static void render(void)
{
    surface_t *s = &hypervisor_surface;
    if (!s->pixels) return;

    draw_menubar(s);
    draw_outer_box(s);
    draw_content(s);
    draw_hotkey_strip(s);
    /* 활성 시만 — 본문 위에 덮어 그림.  Goto / Find / Dropdown 상호배타. */
    draw_goto_modal(s);
    draw_find_modal(s);
    draw_dropdowns(s);

    s->used.x = 0;
    s->used.y = 0;
    s->used.w = UI_COLS * UI_CELL_W;
    s->used.h = UI_ROWS * UI_CELL_H;
    s->dirty  = s->used;
}

/* ================================================================== */
/* Key handling                                                        */
/* ================================================================== */

void ui_memview_handle_key(UINT16 key, BOOLEAN down)
{
    if (!down) return;

    /* Goto / Find modal 활성 시 모든 입력 흡수 — 본체 키 처리는 dismiss 후.
     * Dropdown 도 같은 우선순위로 흡수, 단 modal 이 먼저 (modal 활성 중
     * dropdown 진입 막힘).*/
    if (mv_state.goto_active) {
        goto_handle_key(key);
        return;
    }
    if (mv_state.find_active) {
        find_handle_key(key);
        return;
    }
    if (dd_is_open()) {
        dd_handle_key(key);
        return;
    }

    /* F10 — Edit 메뉴 열기 (dropdown 진입 표준). */
    if (!KBD_KEY_IS_E0(key) && (UINT8)(key & 0xFF) == 0x44) {
        dd_open(0);
        return;
    }

    if (KBD_KEY_IS_E0(key)) {
        switch (KBD_KEY_CODE(key)) {
        case 0x4B: cursor_move(-1);                            return;  /* ← */
        case 0x4D: cursor_move(+1);                            return;  /* → */
        case 0x48: cursor_move(-(INT64)BYTES_PER_ROW);         return;  /* ↑ */
        case 0x50: cursor_move(+(INT64)BYTES_PER_ROW);         return;  /* ↓ */
        case 0x49: cursor_move(-(INT64)BYTES_PER_PAGE);        return;  /* PgUp */
        case 0x51: cursor_move(+(INT64)BYTES_PER_PAGE);        return;  /* PgDn */
        case 0x47:                                                       /* Home */
            mv_state.cursor_linear = 0;
            mv_state.edit_nibble_high = TRUE;
            cursor_ensure_visible();
            mv_state.dirty = TRUE;
            return;
        case 0x4F:                                                       /* End */
            mv_state.cursor_linear = (g_guest_ram_size > 0)
                                       ? g_guest_ram_size - 1 : 0;
            mv_state.edit_nibble_high = TRUE;
            cursor_ensure_visible();
            mv_state.dirty = TRUE;
            return;
        default: return;
        }
    }

    UINT8 sc = (UINT8)(key & 0xFF);

    /* F2 — edit mode 토글.  F1/F3/F5/G/Tab 같은 명령 키는 모드 무관 작동
     * (모드 안에서도 메뉴/네비는 살아있음).  ASCII / hex 입력만 edit
     * mode 한정. */
    if (sc == 0x3C) {                                         /* F2 */
        mv_state.edit_mode = !mv_state.edit_mode;
        mv_state.edit_nibble_high = TRUE;
        mv_state.dirty = TRUE;
        return;
    }

    /* Ctrl+Z — Undo (edit mode 무관, 변경 있으면 복원 가능). */
    if (sc == 0x2C /* Z */ && kbd_dev_is_pressed(0x1D /* Left Ctrl */)) {
        undo_one();
        return;
    }

    /* Edit mode 입력 — 명령 키 (F*, Tab, G 등) 가 위 switch 에서 먼저
     * 처리되도록 그 다음 분기. */
    if (mv_state.edit_mode) {
        /* hex 영역: 0-9 a-f A-F → nibble */
        if (mv_state.cursor_col == MV_COL_HEX) {
            INT32 nib = -1;
            /* scan code → '0'-'9' 또는 'a'-'f' 매핑.  단순화: ASCII char
             * 직접 매핑 안 가능 (PS/2 set 1 scan code 라).  주요 키만:
             *   '0'..'9' top row = 0x0B, 0x02..0x0A
             *   'a' = 0x1E, 'b' = 0x30, 'c' = 0x2E, 'd' = 0x20,
             *   'e' = 0x12, 'f' = 0x21 */
            switch (sc) {
            case 0x0B: nib = 0; break;
            case 0x02: nib = 1; break; case 0x03: nib = 2; break;
            case 0x04: nib = 3; break; case 0x05: nib = 4; break;
            case 0x06: nib = 5; break; case 0x07: nib = 6; break;
            case 0x08: nib = 7; break; case 0x09: nib = 8; break;
            case 0x0A: nib = 9; break;
            case 0x1E: nib = 0xA; break; case 0x30: nib = 0xB; break;
            case 0x2E: nib = 0xC; break; case 0x20: nib = 0xD; break;
            case 0x12: nib = 0xE; break; case 0x21: nib = 0xF; break;
            default: break;
            }
            if (nib >= 0) {
                /* Nibble 단위 즉시 commit — Setup UI 의 CMOS 시간 필드와
                 * 동일 패턴.  high 입력 = byte 의 상위 4-bit 만 변경 (하위
                 * 유지), low 입력 = 반대.  low 까지 입력해야 byte advance —
                 * 사용자가 한 자리만 바꿔도 RAM 즉시 반영. */
                UINT8 old = mv_read8(mv_state.cursor_linear);
                UINT8 v;
                if (mv_state.edit_nibble_high) {
                    v = (UINT8)(((UINT8)nib << 4) | (old & 0x0F));
                } else {
                    v = (UINT8)((old & 0xF0) | (UINT8)nib);
                }
                if (!mv_write8(mv_state.cursor_linear, v)) {
                    ui_toast_show("Write blocked (unmapped or beyond RAM)");
                    return;
                }
                if (mv_state.edit_nibble_high) {
                    mv_state.edit_nibble_high = FALSE;
                    mv_state.dirty = TRUE;
                } else {
                    /* low nibble commit → 다음 byte 의 high 로. */
                    cursor_move(+1);   /* cursor_move 가 nibble reset + dirty */
                }
                return;
            }
        } else {
            /* ASCII 영역: printable ASCII → 1 byte commit + advance. */
            UINT8 ch = (UINT8)mv_scancode_to_ascii(key);
            if (ch >= 0x20 && ch < 0x7F) {
                if (!mv_write8(mv_state.cursor_linear, ch))
                    ui_toast_show("Write blocked (unmapped or beyond RAM)");
                else
                    cursor_move(+1);
                mv_state.dirty = TRUE;
                return;
            }
        }
        /* edit mode 인데 매핑 안 되는 키 — 무시 (F1/F3/Tab 등은 위에서 처리). */
    }

    switch (sc) {
    case 0x22:                                                /* G — Goto */
        prompt_goto();
        return;
    case 0x32:                                                /* M — Address mode */
        mv_state.addr_seg_off = !mv_state.addr_seg_off;
        mv_state.dirty = TRUE;
        return;
    case 0x3D: {                                              /* F3 / Shift+F3 — Find */
        BOOLEAN shift = kbd_dev_is_pressed(0x2A) || kbd_dev_is_pressed(0x36);
        prompt_find(shift /* backward */);
        return;
    }
    case 0x31: {                                              /* N — Find Next (n forward, N backward) */
        BOOLEAN shift = kbd_dev_is_pressed(0x2A) || kbd_dev_is_pressed(0x36);
        find_again(shift /* backward */);
        return;
    }
    case 0x3B:                                                /* F1 — General Help */
        show_help();
        return;
    case 0x0F:                                                /* Tab — column toggle */
        mv_state.cursor_col = (mv_state.cursor_col == MV_COL_HEX)
                                ? MV_COL_ASCII : MV_COL_HEX;
        mv_state.edit_nibble_high = TRUE;        /* column 바뀌면 누적 reset */
        mv_state.dirty = TRUE;
        return;
    default:
        return;
    }
}

/* ================================================================== */
/* Public API                                                          */
/* ================================================================== */

void ui_memview_enter(void)
{
    mv_state.exit_request    = UI_MEMVIEW_EXIT_NONE;
    mv_state.goto_active     = FALSE;
    mv_state.find_active     = FALSE;
    mv_state.find_last_len   = 0;   /* 세션 시작마다 검색 history 비움 */
    mv_state.find_last_buf[0] = 0;
    mv_state.dd_state        = DD_CLOSED;
    mv_state.dd_menu_idx     = 0;
    mv_state.dd_item_idx     = 0;
    mv_state.pending_exit_confirm = FALSE;
    snap_init_viewport();
    undo_count = 0;
    render();
    mv_state.dirty = FALSE;
    serial_print("[ui-memview] enter\n");
}

void ui_memview_leave(void)
{
    mv_state.dirty                = FALSE;
    mv_state.exit_request         = UI_MEMVIEW_EXIT_NONE;
    mv_state.goto_active          = FALSE;
    mv_state.find_active          = FALSE;
    mv_state.dd_state             = DD_CLOSED;
    mv_state.pending_exit_confirm = FALSE;
    serial_print("[ui-memview] leave\n");
}

/* 변경 있는 상태에서 exit 시도 — Keep/Discard/Cancel 3-way 모달 띄움.
 * TRUE 반환 = 모달이 떴으니 caller 는 exit 보류, FALSE = 즉시 나가도 됨. */
static BOOLEAN maybe_confirm_exit(void)
{
    if (undo_count == 0) return FALSE;
    if (mv_state.pending_exit_confirm) return FALSE;  /* 이미 떠 있음 */
    ui_modal_3way("Memory Viewer",
                  "Apply changes before exit?",
                  "Apply", "Discard", "Cancel");
    mv_state.pending_exit_confirm = TRUE;
    return TRUE;
}

BOOLEAN ui_memview_handle_escape(void)
{
    if (mv_state.goto_active) {
        mv_state.goto_active = FALSE;
        mv_state.dirty = TRUE;
        return TRUE;
    }
    if (mv_state.find_active) {
        mv_state.find_active = FALSE;
        mv_state.dirty = TRUE;
        return TRUE;
    }
    if (dd_is_open()) {
        dd_close();
        return TRUE;
    }
    if (maybe_confirm_exit()) return TRUE;
    return FALSE;
}

void ui_memview_tick(void)
{
    /* exit-confirm 모달 dismiss 분기 — modal 가 닫혔는데 플래그 남아있으면
     * 사용자 응답 분기. */
    if (mv_state.pending_exit_confirm && !ui_modal_is_visible()) {
        mv_state.pending_exit_confirm = FALSE;
        if (!ui_modal_was_cancelled()) {
            UINT8 b = ui_modal_button_idx();
            if (b == 0) {                /* Apply — 변경 유지하고 나감 */
                mv_state.exit_request = UI_MEMVIEW_EXIT_SETUP;
            } else if (b == 1) {         /* Discard — 변경 무효화 후 나감 */
                discard_all_edits();
                mv_state.edit_nibble_high = TRUE;
                mv_state.exit_request = UI_MEMVIEW_EXIT_SETUP;
            }
            /* b == 2 (Cancel) = no-op, 메모리 뷰어 유지 */
        }
        mv_state.dirty = TRUE;
    }
    if (mv_state.dirty) {
        render();
        mv_state.dirty = FALSE;
    }
}

ui_memview_exit_t ui_memview_consume_exit_request(void)
{
    ui_memview_exit_t r = mv_state.exit_request;
    mv_state.exit_request = UI_MEMVIEW_EXIT_NONE;
    return r;
}

void ui_memview_handle_hover(INT32 px, INT32 py)
{
    /* Dropdown 열려있으면 hover 가 항목 highlight 이동.  hit_test_dropdown
     * 이 separator / 박스 밖 모두 -1 반환. */
    if (dd_is_open()) {
        INT32 idx = hit_test_dropdown(px, py);
        if (idx >= 0 && mv_state.dd_item_idx != (UINT8)idx) {
            mv_state.dd_item_idx = (UINT8)idx;
            mv_state.dirty = TRUE;
        }
        return;
    }
    (void)px; (void)py;
}

BOOLEAN ui_memview_handle_click(INT32 px, INT32 py, UINT8 button)
{
    /* 자체 modal 활성 시 — 우클릭 = dismiss (Esc 등가), 좌클릭 = 흡수만.
     * ui_modal_3way 활성은 여기 안 옴 (ui.c 가 ui_modal_handle_click 로 라우팅). */
    if (mv_state.goto_active) {
        if (button == 1) {
            mv_state.goto_active = FALSE;
            mv_state.dirty = TRUE;
        }
        return TRUE;
    }
    if (mv_state.find_active) {
        if (button == 1) {
            mv_state.find_active = FALSE;
            mv_state.dirty = TRUE;
        }
        return TRUE;
    }

    /* Dropdown 활성 — 박스 안 항목 클릭 = activate, 메뉴바 라벨 클릭 =
     * switch / toggle close, 그 외 / 우클릭 = 닫기. */
    if (dd_is_open()) {
        if (button == 0) {
            INT32 row = hit_test_dropdown(px, py);
            if (row >= 0) {
                mv_state.dd_item_idx = (UINT8)row;
                dd_activate_current();
                return TRUE;
            }
            UINT8 mb = hit_test_menubar(px, py);
            if (mb != 0xFF) {
                if (mb == mv_state.dd_menu_idx) dd_close();
                else                            dd_switch_menu(mb);
                return TRUE;
            }
            dd_close();
            return TRUE;
        }
        /* 우클릭 등 — 닫고 흡수. */
        dd_close();
        return TRUE;
    }

    /* 우클릭 = Exit.  변경 있으면 confirm 모달, 없으면 즉시 leave (consumed=FALSE). */
    if (button == 1) {
        if (maybe_confirm_exit()) return TRUE;
        return FALSE;
    }

    /* 좌클릭 — 메뉴바 라벨, 또는 본문 셀. */
    if (button == 0) {
        UINT8 mb = hit_test_menubar(px, py);
        if (mb != 0xFF) {
            dd_open(mb);
            return TRUE;
        }
        /* 셀 hit-test — hex 영역 (col 13..59) 또는 ASCII 영역 (col 62..77),
         * body 행 4..22 안.  HEX 영역은 byte 당 3 cells (HH + gap), gap cell
         * hit 도 좌측 byte 로 snap.  ASCII 는 1 cell = 1 byte. */
        INT32 cx = px / (INT32)UI_CELL_W;
        INT32 cy = py / (INT32)UI_CELL_H;
        if (cy >= (INT32)BODY_ROW_FIRST && cy <= (INT32)BODY_ROW_LAST) {
            INT32 row_in_body = cy - (INT32)BODY_ROW_FIRST;
            INT32 byte_idx = -1;
            mv_col_t new_col = mv_state.cursor_col;
            if (cx >= (INT32)HEX_COL && cx < (INT32)(HEX_COL + HEX_W)) {
                byte_idx = (cx - (INT32)HEX_COL) / 3;
                new_col  = MV_COL_HEX;
            } else if (cx >= (INT32)ASCII_COL &&
                       cx < (INT32)(ASCII_COL + ASCII_W)) {
                byte_idx = cx - (INT32)ASCII_COL;
                new_col  = MV_COL_ASCII;
            }
            if (byte_idx >= 0 && byte_idx < (INT32)BYTES_PER_ROW) {
                UINT64 new_cursor = mv_state.vp_linear
                                  + (UINT64)row_in_body * BYTES_PER_ROW
                                  + (UINT64)byte_idx;
                if (new_cursor < g_guest_ram_size) {
                    mv_state.cursor_linear    = new_cursor;
                    mv_state.cursor_col       = new_col;
                    mv_state.edit_nibble_high = TRUE;
                    mv_state.dirty            = TRUE;
                }
            }
        }
    }
    return TRUE;
}
