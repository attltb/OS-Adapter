/*
 * ui_exec.c — Execution State Layer 3 풀스크린 (720×400).
 *
 * 레이아웃 (docs/host/DESIGN-HYPERVISOR-UI.md §App: Execution State):
 *   Row 0      : 메뉴바 (E_dit / G_o, 우측 타이틀, edit mode 시 [Edit Mode])
 *   Row 1      : 외곽 박스 상단 ╔═╤═╗   (║ 만남점은 ╦/╩)
 *   Rows 2..22 : body — 좌측 disasm (col 1..46) / ║col 47 / 우측 regs+stack
 *   Row 23     : 외곽 박스 하단 ╚═╧═╝
 *   Row 24     : 핫키 스트립 (F1 Help / F10 Menu / G Goto / F2 Edit / Esc Exit)
 *
 * 우측 패널 수평 분할 (║col 47 의 만남점 ╠/╣):
 *   Rows 2..11 : Mode banner + GP regs + 세그먼트 selector + IP + FLAGS
 *   Row 12     : 가로 분할선 ╠══╣
 *   Rows 13..22: SS:SP + stack words/dwords
 *
 * Disasm pane: view_start 부터 forward decode.  cursor (cyan ▶) 가 ↑↓ 로
 * 이동하고 edge 에서 스크롤.  IP 행은 red ▶, cursor 와 겹치면 yellow.
 * Forward history + realign 휴리스틱으로 backward 스크롤.
 *
 * Edit: F2 → 필드 nav (level 1, 전체 셀 invert).  Enter → cell-edit (level 2,
 * 한 자리 cyan overlay).  값 변경은 vCPU 에 즉시 commit, Undo 는 cell-edit
 * 트랜잭션 단위.  disasm/stack view 는 view_snap 으로 frozen, cell-edit 종료
 * 마다 sync (IP/CS 변경 시 새 IP 로 점프).  Apply/Discard/Cancel modal 은
 * app 종료 시점에서만.
 */

#include "ui/ui_exec.h"
#include "ui/ui_draw.h"
#include "ui/ui_modal.h"
#include "ui/ui_palette.h"
#include "ui/layer3_chrome.h"
#include "ui/ui_setup.h"
#include "ui/ui_toast.h"
#include "render/render_ctx.h"
#include "render/surface.h"
#include "driver/kbd_dev.h"
#include "tools/disasm.h"
#include "tools/serial.h"
#include "vm.h"
#include "guest/command.h"   /* dc_note_write — §smc-guard 장부 */

#include <efilib.h>

/* ================================================================== */
/* Layout                                                              */
/* ================================================================== */

/* 화면 폭/높이 = UI_COLS / UI_ROWS (ui_draw.h).  메뉴바/핫키 행은
 * LAYER3_MENUBAR_ROW / LAYER3_HOTKEY_ROW (layer3_chrome.h). */
#define BOX_TOP_ROW        1
#define BODY_ROW_FIRST     2
#define BODY_ROW_LAST      22
#define BOX_BOT_ROW        23

/* 좌 disasm 47 cells / col 47 = ║ / 우 regs+stack 31 cells (col 48..78). */
#define DISASM_X_FIRST     1
#define DISASM_X_LAST      46
#define DISASM_W           (DISASM_X_LAST - DISASM_X_FIRST + 1)   /* 46 */
#define DIVIDER_COL        47
#define RIGHT_X_FIRST      48
#define RIGHT_X_LAST       78
#define RIGHT_W            (RIGHT_X_LAST - RIGHT_X_FIRST + 1)     /* 31 */

#define DISASM_VIS_ROWS    (BODY_ROW_LAST - BODY_ROW_FIRST + 1)   /* 21 */

/* 우측 패널 수평 분할 */
#define REGS_ROW_FIRST     2
#define REGS_ROW_LAST      11
#define HSPLIT_ROW         12
#define STACK_ROW_FIRST    13
#define STACK_ROW_LAST     22
#define STACK_VIS_ROWS     (STACK_ROW_LAST - STACK_ROW_FIRST + 1) /* 10 */

/* ================================================================== */
/* CPU state snapshot (taken at enter / refresh)                       */
/* ================================================================== */

typedef struct {
    /* GPRs — 64-bit storage but display per mode */
    UINT64 rax, rbx, rcx, rdx, rsi, rdi, rbp, rsp;
    UINT64 rip, rflags;

    /* 세그먼트 — selector + base (base 만 disasm linear 계산에 사용) */
    UINT16 cs_sel, ds_sel, es_sel, ss_sel, fs_sel, gs_sel;
    UINT64 cs_base;             /* cs:rip → linear */
    UINT64 ss_base;             /* ss:sp  → linear (스택 fetch 용) */

    /* CR0 + CS.D — 모드 판정 */
    UINT64 cr0;
    BOOLEAN cs_d_32;            /* CS.attrib bit11 (D/B) */

    /* 진입 시점 disasm 시작 주소 = CS:IP linear */
    UINT64 disasm_linear;
} exec_snap_t;

typedef enum {
    EXEC_MODE_REAL_16    = 0,
    EXEC_MODE_PROT_16    = 1,
    EXEC_MODE_PROT_32    = 2,
} exec_mode_t;

/* 편집 가능 레지스터 식별자 — cell 의 reg 필드.  REG_STACK 은 가상 식별자로
 * sub_idx = 스택 슬롯 인덱스 (0..STACK_VIS_ROWS-3).  값 읽기/쓰기는 view_snap
 * 의 SS:SP 기준 계산한 linear 주소의 guest memory 로 향함. */
typedef enum {
    REG_AX = 0, REG_BX, REG_CX, REG_DX,
    REG_SI, REG_DI, REG_BP, REG_SP,
    REG_CS, REG_DS, REG_ES, REG_SS, REG_FS, REG_GS,
    REG_IP,
    REG_FLAGS,
    REG_STACK,
} reg_id_t;

/* 한 cell = 한 편집 단위 (필드).  Hex 레지스터는 전체 값 하나가 한 필드
 * (width = 4 또는 8 nibble), FLAGS 는 각 비트가 자체 필드 (width = 1).
 * row/col = 화면 절대 좌표, col = 필드 값의 가장 왼쪽 char 자리.
 * sub_idx = FLAGS bit 의 flags_map[] 인덱스 (hex 필드는 0, 무의미). */
typedef struct {
    UINT8 reg;
    UINT8 sub_idx;
    UINT8 row;
    UINT8 col;
    UINT8 width;
} edit_cell_t;

#define EDIT_CELLS_MAX     200

/* Undo 엔트리 — 한 cell-edit 트랜잭션 = 한 entry (Enter 로 들어가서 Enter/Esc
 * 로 빠져나오는 한 묶음).  중간의 개별 nibble write / spin / toggle 은 라이브
 * 커밋만 하고 undo 안 쌓음.
 *   reg     : reg_id_t (REG_AX..REG_STACK)
 *   sub_idx : REG_FLAGS = flags_map 비트 idx, REG_STACK = 슬롯 idx, hex = 0
 *   old_val : 트랜잭션 시작 시점의 셀 전체 값 (16/32-bit hex 또는 FLAGS 0/1). */
typedef struct {
    UINT8  reg;
    UINT8  sub_idx;
    UINT16 _pad;
    UINT32 old_val;
} undo_entry_t;

#define UNDO_MAX 512

static struct {
    BOOLEAN          dirty;
    ui_exec_exit_t   exit_request;
    exec_snap_t      snap;
    /* draw_disasm / draw_stack 가 읽는 "frozen" 뷰.  Edit mode 진입 ~ 종료
     * 사이엔 안 바뀜 — IP/CS/SS/SP 셀 편집 결과는 regs 패널에만 즉시 반영되고
     * 좌측 disasm / 우하단 stack 은 edit mode 빠져나올 때 한꺼번에 재계산. */
    exec_snap_t      view_snap;
    exec_mode_t      mode;

    /* Disasm 뷰포트 — view_start 부터 forward 디코드.  IP 와 독립.  cursor_row
     * 가 cyan ▶ 위치 (0..DISASM_VIS_ROWS-1).  ↓ 가 bottom 도달 시 첫 명령
     * 길이를 fwd_hist 에 push 하고 view_start 전진.  ↑ 가 top 도달 시 history
     * pop 으로 정확히 후퇴, 비어있으면 realign 휴리스틱, 그것도 실패하면
     * byte-level fallback.  snap_capture (Layer 3 enter / F5) 에서 리셋. */
    UINT64           view_start;
    UINT32           cursor_row;
    UINT32           fwd_hist[64];
    UINT32           fwd_hist_count;

    /* 편집 모드 — F2 토글.  Level 1 = 필드 nav (cell_edit=FALSE, 전체
     * 필드 invert, 화살표 = 필드 이동).  Enter → Level 2 (cell_edit=TRUE,
     * nibble_idx 한 자리만 invert, 화살표 = 값 수정 — hex 는 Left/Right
     * nibble 이동, FLAGS 는 Up/Down 토글). */
    BOOLEAN          edit_mode;
    BOOLEAN          cell_edit;
    UINT32           cell_edit_orig_val;  /* cell-edit 시작 시점의 셀 값 (트랜잭션 비교용) */
    edit_cell_t      cells[EDIT_CELLS_MAX];
    UINT32           cell_count;
    UINT32           cur_cell;
    UINT8            nibble_idx;       /* hex cell 내 입력 진행 위치 (0=MS, advance) */

    /* Undo 스택 — 각 keypress 마다 push, Ctrl+Z 로 한 단계씩 pop. */
    undo_entry_t     undo_stack[UNDO_MAX];
    UINT32           undo_count;

    /* App exit confirm — Esc/Alt-X 로 Layer 3 나갈 때 undo 비어있지 않으면 모달. */
    BOOLEAN          pending_exit_confirm;

    /* Dropdown 메뉴 — F10 또는 menubar 라벨 클릭으로 진입.  Cascade 없음. */
    UINT8            dd_state;        /* DD_CLOSED / DD_OPEN */
    UINT8            dd_menu_idx;     /* 0 = Edit, 1 = Go */
    UINT8            dd_item_idx;     /* 현재 메뉴 안 선택 행 */

    /* Goto Address modal — view_snap.cs_d_32 따라 seg:off (16-bit) 또는 linear
     * (32-bit) 입력.  hex digit 만, fixed-width.  prefill = 현재 cursor 가
     * 가리키는 주소.  Enter = view_start 점프 + cursor_row=0. */
    BOOLEAN          goto_active;
    BOOLEAN          goto_seg_off;
    UINT8            goto_field;             /* 0 = seg / linear, 1 = off */
    char             goto_buf[2][9];         /* null-term, max 4 or 8 chars */
    UINT8            goto_len[2];
    UINT8            goto_cur[2];            /* insert cursor 위치 (0..len) */
    UINT8            goto_max[2];            /* 4 또는 8 */
} ex_state;

#define DD_CLOSED   0
#define DD_OPEN     1
#define DD_N_MAIN   2

/* FLAGS bit 매핑 (draw_flags_line 과 동일).  9개. */
static const struct { UINT8 bit; char ch; } flags_map[] = {
    {11, 'O'}, {10, 'D'}, { 9, 'I'}, { 8, 'T'},
    { 7, 'S'}, { 6, 'Z'}, { 4, 'A'}, { 2, 'P'}, { 0, 'C'},
};
#define FLAGS_BIT_COUNT 9

/* ================================================================== */
/* Forward declarations                                                */
/* ================================================================== */

/* disasm_scroll_* 가 guest_mem_read_bytes 보다 위에 정의돼 있어 필요. */
static UINT32 guest_mem_read_bytes(UINT64 gpa, UINT8 *buf, UINT32 n);
static UINT16 guest_mem_read16(UINT64 gpa);
static UINT32 guest_mem_read32(UINT64 gpa);
static void   guest_mem_write8(UINT64 gpa, UINT8 val);

/* cell_chars 가 cell_read_value 보다 위에 정의돼 있어 필요. */
static UINT64 cell_read_value(const edit_cell_t *c, UINT32 *out_nibbles);

/* render() 가 draw_dropdowns / draw_goto_modal 보다 위에 정의돼 있어 필요. */
static void draw_dropdowns(surface_t *s);
static void draw_goto_modal(surface_t *s);

/* ================================================================== */
/* Snapshot                                                            */
/* ================================================================== */

static exec_mode_t mode_of(UINT64 cr0, BOOLEAN cs_d_32)
{
    BOOLEAN pe = (cr0 & 1ULL) != 0;
    if (!pe)         return EXEC_MODE_REAL_16;
    if (cs_d_32)     return EXEC_MODE_PROT_32;
    return EXEC_MODE_PROT_16;
}

static void snap_capture(void)
{
    if (!vcpu) return;

    /* Read every GPR through the ops vtable (§2.7 (B)) so the viewer shows the
     * ACTIVE backend's register file — the live jit_cpu_t when the
     * JIT is running, the VMCB/VMCS otherwise — instead of a stale
     * vcpu->gprs copy. */
    ex_state.snap.rax    = vcpu_rax(vcpu);
    ex_state.snap.rbx    = vcpu_gpr(vcpu, VM_GPR_RBX);
    ex_state.snap.rcx    = vcpu_gpr(vcpu, VM_GPR_RCX);
    ex_state.snap.rdx    = vcpu_gpr(vcpu, VM_GPR_RDX);
    ex_state.snap.rsi    = vcpu_gpr(vcpu, VM_GPR_RSI);
    ex_state.snap.rdi    = vcpu_gpr(vcpu, VM_GPR_RDI);
    ex_state.snap.rbp    = vcpu_gpr(vcpu, VM_GPR_RBP);
    ex_state.snap.rsp    = vcpu_rsp(vcpu);
    ex_state.snap.rip    = vcpu_rip(vcpu);
    ex_state.snap.rflags = vcpu_rflags(vcpu);

    vm_seg_t cs = vcpu_seg(vcpu, VM_SEG_CS);
    vm_seg_t ds = vcpu_seg(vcpu, VM_SEG_DS);
    vm_seg_t es = vcpu_seg(vcpu, VM_SEG_ES);
    vm_seg_t ss = vcpu_seg(vcpu, VM_SEG_SS);
    vm_seg_t fs = vcpu_seg(vcpu, VM_SEG_FS);
    vm_seg_t gs = vcpu_seg(vcpu, VM_SEG_GS);

    ex_state.snap.cs_sel  = cs.selector;
    ex_state.snap.ds_sel  = ds.selector;
    ex_state.snap.es_sel  = es.selector;
    ex_state.snap.ss_sel  = ss.selector;
    ex_state.snap.fs_sel  = fs.selector;
    ex_state.snap.gs_sel  = gs.selector;
    ex_state.snap.cs_base = cs.base;
    ex_state.snap.ss_base = ss.base;

    ex_state.snap.cr0     = vcpu_cr0(vcpu);
    /* D/B bit 위치는 backend 마다 다름 — vm_seg_is_32bit 가 분기.
     * SVM=bit 10, VMX=bit 14. */
    ex_state.snap.cs_d_32 = vm_seg_is_32bit(cs);

    ex_state.snap.disasm_linear =
        ex_state.snap.cs_base + ex_state.snap.rip;

    ex_state.mode = mode_of(ex_state.snap.cr0, ex_state.snap.cs_d_32);

    /* Live snap 과 view 동기화 — edit mode 밖 / F5 refresh 시점은 둘이 같음. */
    ex_state.view_snap = ex_state.snap;

    /* Disasm 뷰포트 리셋 — 현재 IP 가 row 0 으로 오게.  사용자 스크롤
     * 히스토리도 클리어 (F5 = 신선한 뷰 의도). */
    ex_state.view_start     = ex_state.snap.cs_base + ex_state.snap.rip;
    ex_state.cursor_row     = 0;
    ex_state.fwd_hist_count = 0;
}

/* ================================================================== */
/* Disasm scroll                                                       */
/* ================================================================== */

/* ↓ 가 bottom edge 도달 시 호출 — 첫 visible 명령 길이를 fwd_hist 에 push
 * 하고 view_start 를 그만큼 전진.  히스토리 cap = 64, 초과 시 가장 오래된 것
 * FIFO drop. */
static void disasm_scroll_down(void)
{
    UINT8 buf[15];
    guest_mem_read_bytes(ex_state.view_start, buf, 15);
    disasm_result_t r;
    disasm_one(buf, 15, ex_state.view_start, ex_state.view_snap.cs_d_32, &r);
    if (r.length == 0) r.length = 1;

    UINT32 cap = sizeof(ex_state.fwd_hist) / sizeof(ex_state.fwd_hist[0]);
    if (ex_state.fwd_hist_count < cap) {
        ex_state.fwd_hist[ex_state.fwd_hist_count++] = r.length;
    } else {
        for (UINT32 i = 1; i < cap; i++)
            ex_state.fwd_hist[i - 1] = ex_state.fwd_hist[i];
        ex_state.fwd_hist[cap - 1] = r.length;
    }
    ex_state.view_start += r.length;
}

/* Cell-edit 트랜잭션 종료 시점 (Level 2 → Level 1) + edit_mode 전체 종료
 * 시점 양쪽에서 호출.  IP/CS 가 entry 시점 (view_snap) 대비 변했으면 disasm
 * 뷰포트를 새 IP 로 리셋 (F5 와 동일 — cursor + IP 둘 다 새 위치).  안
 * 변했으면 view_snap 만 sync (스택 패널 주소가 새 SS:SP 반영, disasm 스크롤
 * 위치 보존).  이름은 _on_exit 지만 cell-edit 종료 시에도 호출됨. */
static void disasm_view_sync_on_exit(void)
{
    UINT64 entry_ip_lin = ex_state.view_snap.cs_base + ex_state.view_snap.rip;
    UINT64 curr_ip_lin  = ex_state.snap.cs_base + ex_state.snap.rip;
    if (entry_ip_lin != curr_ip_lin) {
        ex_state.view_start     = curr_ip_lin;
        ex_state.cursor_row     = 0;
        ex_state.fwd_hist_count = 0;
    }
    ex_state.view_snap = ex_state.snap;
}

/* ↑ 가 top edge 도달 시 호출 — 우선 fwd_hist 에서 정확한 길이 pop, 비어 있으면
 * realign 휴리스틱: s=1..15 중 view_start-s 에서 forward decode 길이 == s 인
 * 가장 큰 s 채택 (압도적으로 1-byte candidate 가 흔하므로 가장 큰 매치가 실제
 * 명령일 확률 높음).  매치 없으면 byte-level fallback (-1) — 다음 ↑ 몇 번에
 * 재정렬됨. */
static void disasm_scroll_up(void)
{
    if (ex_state.fwd_hist_count > 0) {
        UINT32 L = ex_state.fwd_hist[--ex_state.fwd_hist_count];
        ex_state.view_start -= L;
        return;
    }

    if (ex_state.view_start < 15) {
        if (ex_state.view_start > 0) ex_state.view_start--;
        return;
    }

    BOOLEAN d32 = ex_state.view_snap.cs_d_32;
    UINT32 best_s = 0;
    for (UINT32 s = 1; s <= 15; s++) {
        UINT64 try_start = ex_state.view_start - s;
        UINT8 buf[15];
        guest_mem_read_bytes(try_start, buf, 15);
        disasm_result_t r;
        disasm_one(buf, 15, try_start, d32, &r);
        if (r.length == s) best_s = s;
    }
    if (best_s > 0) ex_state.view_start -= best_s;
    else            ex_state.view_start -= 1;
}

/* ================================================================== */
/* Guest memory read helper (per-page indirection via guest_pages[])   */
/* ================================================================== */

static UINT8 guest_mem_read8(UINT64 gpa)
{
    UINTN idx = (UINTN)(gpa >> GUEST_PAGE_SHIFT);
    if (idx >= g_guest_num_pages) return 0;
    UINT8 *page = guest_pages[idx];
    if (!page) return 0;
    return page[gpa & 0xFFF];
}

static UINT16 guest_mem_read16(UINT64 gpa)
{
    return (UINT16)guest_mem_read8(gpa) |
           ((UINT16)guest_mem_read8(gpa + 1) << 8);
}

static UINT32 guest_mem_read32(UINT64 gpa)
{
    return (UINT32)guest_mem_read16(gpa) |
           ((UINT32)guest_mem_read16(gpa + 2) << 16);
}

/* 15 byte 까지 읽어 buf 채움.  페이지 경계 cross 안전. */
static UINT32 guest_mem_read_bytes(UINT64 gpa, UINT8 *buf, UINT32 n)
{
    for (UINT32 i = 0; i < n; i++) buf[i] = guest_mem_read8(gpa + i);
    return n;
}

static void guest_mem_write8(UINT64 gpa, UINT8 val)
{
    UINTN idx = (UINTN)(gpa >> GUEST_PAGE_SHIFT);
    if (idx >= g_guest_num_pages) return;
    UINT8 *page = guest_pages[idx];
    if (!page) return;
    page[gpa & 0xFFF] = val;
    dc_note_write((UINT32)gpa, 1u);               /* ★호스트 쓰기도 «쓰기» 다 — 그 바이트를 덮는 블록을 장부가 죽인다 */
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

static UINT32 str_copy_n(char *dst, UINT32 cap, const char *src)
{
    UINT32 i = 0;
    while (src[i] && i < cap - 1) { dst[i] = src[i]; i++; }
    dst[i] = 0;
    return i;
}

/* ================================================================== */
/* Render — chrome                                                     */
/* ================================================================== */

/* ================================================================== */
/* Edit cell — value 추출 / 화면 좌표 빌드                              */
/* ================================================================== */

/* reg → 현재 값 + nibble 개수.  d32 / 16-bit 모드 자동.  FLAGS 는 ncount 9. */
static UINT64 reg_value(reg_id_t r, UINT32 *out_nibbles)
{
    const exec_snap_t *S = &ex_state.snap;
    BOOLEAN d32 = S->cs_d_32;
    UINT32 nc = d32 ? 8 : 4;
    UINT64 mask = d32 ? 0xFFFFFFFFULL : 0xFFFFULL;
    switch (r) {
    case REG_AX: *out_nibbles = nc; return S->rax & mask;
    case REG_BX: *out_nibbles = nc; return S->rbx & mask;
    case REG_CX: *out_nibbles = nc; return S->rcx & mask;
    case REG_DX: *out_nibbles = nc; return S->rdx & mask;
    case REG_SI: *out_nibbles = nc; return S->rsi & mask;
    case REG_DI: *out_nibbles = nc; return S->rdi & mask;
    case REG_BP: *out_nibbles = nc; return S->rbp & mask;
    case REG_SP: *out_nibbles = nc; return S->rsp & mask;
    case REG_CS: *out_nibbles = 4;  return S->cs_sel;
    case REG_DS: *out_nibbles = 4;  return S->ds_sel;
    case REG_ES: *out_nibbles = 4;  return S->es_sel;
    case REG_SS: *out_nibbles = 4;  return S->ss_sel;
    case REG_FS: *out_nibbles = 4;  return S->fs_sel;
    case REG_GS: *out_nibbles = 4;  return S->gs_sel;
    case REG_IP: *out_nibbles = nc; return S->rip & mask;
    case REG_FLAGS: *out_nibbles = FLAGS_BIT_COUNT; return S->rflags;
    case REG_STACK: break;   /* unreachable — cell_read_value 가 먼저 분기 */
    }
    *out_nibbles = 0; return 0;
}

static char nibble_char(UINT8 n)
{
    return (char)(n < 10 ? '0' + n : 'A' + (n - 10));
}

/* 셀의 현재 표시 char 들을 out[] 에 채움.  out 은 최소 c->width 크기.
 * Hex 필드 / STACK = nibble 들 (MS → LS), FLAGS bit = 글자(set) 또는 '-'(clear). */
static void cell_chars(const edit_cell_t *c, char *out)
{
    if (c->reg == REG_FLAGS) {
        UINT32 nc;
        UINT64 rf = reg_value(REG_FLAGS, &nc);
        out[0] = (rf & (1ULL << flags_map[c->sub_idx].bit))
                 ? flags_map[c->sub_idx].ch : '-';
        return;
    }
    UINT32 nc;
    UINT64 v = cell_read_value(c, &nc);
    for (UINT32 i = 0; i < c->width; i++) {
        UINT32 shift = (nc - 1 - i) * 4;
        out[i] = nibble_char((UINT8)((v >> shift) & 0xF));
    }
}

/* 한 필드 = 한 cell.  draw_regs 의 layout 을 그대로 따라가며 필드 좌표 빌드.
 * Hex 레지스터는 width = nibble 수 (4 또는 8), FLAGS 는 각 비트가 width=1
 * 의 독립 cell — 입력 어휘만 다르고 navigation 은 동일. */
static void edit_cells_build(void)
{
    ex_state.cell_count = 0;
    BOOLEAN d32 = ex_state.snap.cs_d_32;
    UINT8  hex_w  = d32 ? 8 : 4;        /* GP / IP nibble 수 */
    UINT32 widthN = d32 ? 3 : 2;        /* "EAX" vs "AX" */
    UINT32 base   = RIGHT_X_FIRST + 1;
    UINT32 r      = REGS_ROW_FIRST + 2; /* GP 시작 행 */

    static const reg_id_t gp[8] = {
        REG_AX, REG_BX, REG_CX, REG_DX, REG_SI, REG_DI, REG_BP, REG_SP
    };
    UINT32 gp_step = widthN + 1 + hex_w + 2;
    for (UINT32 row = 0; row < 4; row++) {
        for (UINT32 ci = 0; ci < 2; ci++) {
            if (ex_state.cell_count >= EDIT_CELLS_MAX) return;
            UINT32 c_start = base + ci * gp_step + widthN + 1;
            ex_state.cells[ex_state.cell_count++] = (edit_cell_t){
                (UINT8)gp[row * 2 + ci], 0, (UINT8)r, (UINT8)c_start, hex_w
            };
        }
        r++;
    }

    /* 세그먼트 selector — 항상 4-digit. */
    static const reg_id_t seg_pair[3][2] = {
        { REG_CS, REG_DS }, { REG_ES, REG_SS }, { REG_FS, REG_GS }
    };
    UINT32 seg_step = 2 + 1 + 4 + 2;
    UINT32 seg_rows = d32 ? 3 : 2;
    for (UINT32 sr = 0; sr < seg_rows; sr++) {
        for (UINT32 ci = 0; ci < 2; ci++) {
            if (ex_state.cell_count >= EDIT_CELLS_MAX) return;
            UINT32 c_start = base + ci * seg_step + 2 + 1;
            ex_state.cells[ex_state.cell_count++] = (edit_cell_t){
                (UINT8)seg_pair[sr][ci], 0, (UINT8)r, (UINT8)c_start, 4
            };
        }
        r++;
    }

    /* IP. */
    if (r <= REGS_ROW_LAST) {
        UINT32 c_start = base + widthN + 1;
        if (ex_state.cell_count < EDIT_CELLS_MAX) {
            ex_state.cells[ex_state.cell_count++] = (edit_cell_t){
                REG_IP, 0, (UINT8)r, (UINT8)c_start, hex_w
            };
        }
        r++;
    }

    /* FLAGS — "FLAGS  " 7 cell 후 9 개의 1-char cell (각 비트 독립). */
    if (r <= REGS_ROW_LAST) {
        UINT32 c_start = base + 7;
        for (UINT32 n = 0; n < FLAGS_BIT_COUNT; n++) {
            if (ex_state.cell_count >= EDIT_CELLS_MAX) return;
            ex_state.cells[ex_state.cell_count++] = (edit_cell_t){
                REG_FLAGS, (UINT8)n, (UINT8)r, (UINT8)(c_start + n), 1
            };
        }
    }

    /* Stack entries — draw_stack 의 좌표와 동일.  16-bit: "XXXX: VVVV" 의
     * VVVV 자리 (col +7, width 4).  32-bit: "XXXXXXXX: VVVVVVVV" (col +11,
     * width 8).  STACK_ROW_FIRST+2 부터 STACK_VIS_ROWS-2 = 8 행. */
    {
        UINT32 sv_col   = base + (d32 ? 11 : 7) - 1;   /* base = RIGHT_X_FIRST+1, 보정 */
        UINT32 sv_width = d32 ? 8 : 4;
        UINT32 max_entries = STACK_VIS_ROWS - 2;
        for (UINT32 i = 0; i < max_entries; i++) {
            if (ex_state.cell_count >= EDIT_CELLS_MAX) return;
            UINT32 row_screen = STACK_ROW_FIRST + 2 + i;
            ex_state.cells[ex_state.cell_count++] = (edit_cell_t){
                REG_STACK, (UINT8)i, (UINT8)row_screen, (UINT8)sv_col, (UINT8)sv_width
            };
        }
    }
}

/* ↑/↓ — dir 방향으로 행 하나씩 훑으며 셀이 존재하는 첫 행에서 col 거리 가장
 * 가까운 cell 로.  regs(row ~4-11)와 stack(row 15-22) 사이 빈 행 (분할선
 * 포함) 을 자동 건너뜀.  Cell 바뀌면 nibble_idx 리셋. */
static void edit_move_vert(INT32 dir)
{
    if (ex_state.cell_count == 0) return;
    UINT8 cur_row = ex_state.cells[ex_state.cur_cell].row;
    UINT8 cur_col = ex_state.cells[ex_state.cur_cell].col;

    for (INT32 target = (INT32)cur_row + dir; target >= 0 && target < UI_ROWS;
         target += dir) {
        INT32 best = -1;
        UINT32 best_dist = 0xFFFFFFFFu;
        for (UINT32 i = 0; i < ex_state.cell_count; i++) {
            if (ex_state.cells[i].row != target) continue;
            UINT32 d = (ex_state.cells[i].col > cur_col)
                       ? ex_state.cells[i].col - cur_col
                       : cur_col - ex_state.cells[i].col;
            if (d < best_dist) { best_dist = d; best = (INT32)i; }
        }
        if (best >= 0) {
            ex_state.cur_cell = (UINT32)best;
            ex_state.nibble_idx = 0;
            ex_state.dirty = TRUE;
            return;
        }
    }
}

/* ================================================================== */
/* Edit commit — snap + vCPU 양쪽에 값 write                            */
/* ================================================================== */

/* 한 hex 필드의 전체 값을 새 값으로 갱신.  d32/16-bit 자동 마스킹.
 * vcpu 측은 backend 별 ops 사용 — get-modify-set 으로 16-bit 영역만 변경하고
 * 상위 비트 보존.  세그먼트는 real-mode style base = sel<<4 동기. */
static void commit_reg_value(reg_id_t r, UINT64 new_full)
{
    exec_snap_t *S = &ex_state.snap;
    BOOLEAN d32 = S->cs_d_32;
    UINT64 mask = d32 ? 0xFFFFFFFFULL : 0xFFFFULL;

    switch (r) {
    case REG_AX: {
        UINT64 v = vcpu_rax(vcpu);
        v = (v & ~mask) | (new_full & mask);
        vcpu_set_rax(vcpu, v);
        S->rax = v;
        return;
    }
    case REG_BX: S->rbx = (vcpu_gpr(vcpu, VM_GPR_RBX) & ~mask) | (new_full & mask); vcpu_set_gpr(vcpu, VM_GPR_RBX, S->rbx); return;
    case REG_CX: S->rcx = (vcpu_gpr(vcpu, VM_GPR_RCX) & ~mask) | (new_full & mask); vcpu_set_gpr(vcpu, VM_GPR_RCX, S->rcx); return;
    case REG_DX: S->rdx = (vcpu_gpr(vcpu, VM_GPR_RDX) & ~mask) | (new_full & mask); vcpu_set_gpr(vcpu, VM_GPR_RDX, S->rdx); return;
    case REG_SI: S->rsi = (vcpu_gpr(vcpu, VM_GPR_RSI) & ~mask) | (new_full & mask); vcpu_set_gpr(vcpu, VM_GPR_RSI, S->rsi); return;
    case REG_DI: S->rdi = (vcpu_gpr(vcpu, VM_GPR_RDI) & ~mask) | (new_full & mask); vcpu_set_gpr(vcpu, VM_GPR_RDI, S->rdi); return;
    case REG_BP: S->rbp = (vcpu_gpr(vcpu, VM_GPR_RBP) & ~mask) | (new_full & mask); vcpu_set_gpr(vcpu, VM_GPR_RBP, S->rbp); return;
    case REG_SP: {
        UINT64 v = vcpu_rsp(vcpu);
        v = (v & ~mask) | (new_full & mask);
        vcpu_set_rsp(vcpu, v);
        S->rsp = v;
        return;
    }
    case REG_IP: {
        UINT64 v = vcpu_rip(vcpu);
        v = (v & ~mask) | (new_full & mask);
        vcpu_set_rip(vcpu, v);
        S->rip = v;
        S->disasm_linear = S->cs_base + (S->rip & mask);
        return;
    }
    case REG_FLAGS: {
        S->rflags = new_full;
        vcpu_set_rflags(vcpu, new_full);
        return;
    }
    case REG_CS: case REG_DS: case REG_ES: case REG_SS: case REG_FS: case REG_GS: {
        int which = (r == REG_CS) ? VM_SEG_CS :
                    (r == REG_DS) ? VM_SEG_DS :
                    (r == REG_ES) ? VM_SEG_ES :
                    (r == REG_SS) ? VM_SEG_SS :
                    (r == REG_FS) ? VM_SEG_FS : VM_SEG_GS;
        vm_seg_t seg = vcpu_seg(vcpu, which);
        seg.selector = (UINT16)new_full;
        /* Real mode 면 base = sel<<4 동기.  Protected mode 는 descriptor
         * cache 가 별개라 base 손대지 않음 (사용자 책임 영역). */
        if (!(S->cr0 & 1ULL)) {
            seg.base = (UINT64)seg.selector << 4;
        }
        vcpu_set_seg(vcpu, which, seg);
        switch (r) {
        case REG_CS:
            S->cs_sel = seg.selector;
            S->cs_base = seg.base;
            S->disasm_linear = S->cs_base + (S->rip & mask);
            break;
        case REG_DS: S->ds_sel = seg.selector; break;
        case REG_ES: S->es_sel = seg.selector; break;
        case REG_SS: S->ss_sel = seg.selector; S->ss_base = seg.base; break;
        case REG_FS: S->fs_sel = seg.selector; break;
        case REG_GS: S->gs_sel = seg.selector; break;
        default: break;
        }
        return;
    }
    case REG_STACK: return;   /* unreachable — commit_cell_value 가 먼저 분기 */
    }
}

/* ================================================================== */
/* Stack cell — sub_idx (0..STACK_VIS-3) → linear addr / read / write   */
/* ================================================================== */

/* draw_stack 의 addr 계산과 동일 — view_snap 의 SS:SP 기준 frozen 좌표. */
static UINT64 stack_entry_linear(UINT32 sub_idx)
{
    BOOLEAN d32 = ex_state.view_snap.cs_d_32;
    UINT32 entry_size = d32 ? 4 : 2;
    UINT64 sp = ex_state.view_snap.rsp;
    if (!d32) sp &= 0xFFFFULL;
    UINT64 addr = sp + sub_idx * entry_size;
    if (d32) addr &= 0xFFFFFFFFULL; else addr &= 0xFFFFULL;
    return ex_state.view_snap.ss_base + addr;
}

/* cell 의 전체 값을 읽어 반환.  REG_STACK 은 guest memory, 그 외는 reg_value. */
static UINT64 cell_read_value(const edit_cell_t *c, UINT32 *out_nibbles)
{
    if (c->reg == REG_STACK) {
        BOOLEAN d32 = ex_state.view_snap.cs_d_32;
        *out_nibbles = d32 ? 8 : 4;
        UINT64 lin = stack_entry_linear(c->sub_idx);
        return d32 ? (UINT64)guest_mem_read32(lin) : (UINT64)guest_mem_read16(lin);
    }
    return reg_value((reg_id_t)c->reg, out_nibbles);
}

/* cell 에 전체 값 쓰기 — REG_STACK 은 guest memory, 그 외는 commit_reg_value. */
static void commit_cell_value(const edit_cell_t *c, UINT64 new_full)
{
    if (c->reg == REG_STACK) {
        BOOLEAN d32 = ex_state.view_snap.cs_d_32;
        UINT64 lin = stack_entry_linear(c->sub_idx);
        UINT32 n = d32 ? 4 : 2;
        for (UINT32 i = 0; i < n; i++) {
            guest_mem_write8(lin + i, (UINT8)((new_full >> (i * 8)) & 0xFF));
        }
        return;
    }
    commit_reg_value((reg_id_t)c->reg, new_full);
}

/* Undo 스택 push — overflow 시 가장 오래된 entry FIFO drop. */
static void undo_push(reg_id_t r, UINT8 sub_idx, UINT32 old_val)
{
    undo_entry_t e = { (UINT8)r, sub_idx, 0, old_val };
    if (ex_state.undo_count < UNDO_MAX) {
        ex_state.undo_stack[ex_state.undo_count++] = e;
    } else {
        for (UINT32 i = 1; i < UNDO_MAX; i++)
            ex_state.undo_stack[i - 1] = ex_state.undo_stack[i];
        ex_state.undo_stack[UNDO_MAX - 1] = e;
    }
}

/* Cell-edit 트랜잭션 시작 — 현재 셀의 전체 값을 orig 로 캡처. */
static void cell_edit_begin(void)
{
    if (ex_state.cur_cell < ex_state.cell_count) {
        const edit_cell_t *c = &ex_state.cells[ex_state.cur_cell];
        UINT32 nc;
        UINT64 v = cell_read_value(c, &nc);
        ex_state.cell_edit_orig_val = (UINT32)v;
    }
    ex_state.cell_edit = TRUE;
    ex_state.nibble_idx = 0;
}

/* Cell-edit 트랜잭션 종료 — 값이 orig 와 달라졌으면 undo entry push.
 * cell_edit FALSE 도 여기서 설정. */
static void cell_edit_finish(void)
{
    if (ex_state.cur_cell < ex_state.cell_count) {
        const edit_cell_t *c = &ex_state.cells[ex_state.cur_cell];
        UINT32 nc;
        UINT64 curr = cell_read_value(c, &nc);
        if ((UINT32)curr != ex_state.cell_edit_orig_val) {
            undo_push((reg_id_t)c->reg, c->sub_idx, ex_state.cell_edit_orig_val);
        }
    }
    ex_state.cell_edit = FALSE;
}

/* Hex 셀의 nibble idx 위치를 new_nibble (0..15) 로 교체 + 변경 commit.
 * Undo 는 cell-edit 트랜잭션 단위 (cell_edit_finish) 라 여기서 push 안 함.
 * idx 0 = MS nibble.  REG_STACK 도 동일 경로. */
static void hex_write_nibble(const edit_cell_t *c, UINT32 nibble_idx, UINT8 new_nibble)
{
    UINT32 nc;
    UINT64 v = cell_read_value(c, &nc);
    UINT32 shift = (nc - 1 - nibble_idx) * 4;
    UINT64 new_v = (v & ~((UINT64)0xF << shift)) | ((UINT64)new_nibble << shift);
    commit_cell_value(c, new_v);
}

/* FLAGS 의 cell.sub_idx 번 bit 를 new_val (0/1) 로 설정 + commit.
 * Undo 는 트랜잭션 단위라 여기서 push 안 함. */
static void flag_write_bit(UINT8 sub_idx, UINT8 new_val)
{
    UINT8 bit = flags_map[sub_idx].bit;
    UINT64 rf = ex_state.snap.rflags;
    UINT8 old = (UINT8)((rf >> bit) & 1);
    if (old == (new_val & 1)) return;     /* no-op */
    UINT64 mask = 1ULL << bit;
    UINT64 new_rf = (new_val & 1) ? (rf | mask) : (rf & ~mask);
    commit_reg_value(REG_FLAGS, new_rf);
}

/* Undo 1 단계 pop — 셀 전체 값을 트랜잭션 시작 시점의 old_val 로 복원.
 * 복원 후 sync 호출 → IP/CS 변경됐으면 disasm 뷰포트가 새 IP 로 점프하고
 * stack 패널 좌표도 새 SS:SP 반영 (셀-편집 종료와 동일한 효과). */
static void undo_one(void)
{
    if (ex_state.undo_count == 0) return;
    undo_entry_t e = ex_state.undo_stack[--ex_state.undo_count];
    if (e.reg == REG_FLAGS) {
        UINT8 bit = flags_map[e.sub_idx].bit;
        UINT64 rf = ex_state.snap.rflags;
        UINT64 mask = 1ULL << bit;
        UINT64 new_rf = (e.old_val & 1) ? (rf | mask) : (rf & ~mask);
        commit_reg_value(REG_FLAGS, new_rf);
    } else {
        /* hex 레지스터 또는 REG_STACK — commit_cell_value 가 sub_idx 보고 분기. */
        edit_cell_t fake = { e.reg, e.sub_idx, 0, 0, 0 };
        commit_cell_value(&fake, (UINT64)e.old_val);
    }
    disasm_view_sync_on_exit();
    ex_state.dirty = TRUE;
}

/* Undo 스택 전부 복원 — Discard 분기에서 사용. */
static void undo_all(void)
{
    while (ex_state.undo_count > 0) undo_one();
}

/* ================================================================== */
/* Edit input — scancode → action                                      */
/* ================================================================== */

/* PS/2 Set 1 hex digit scancode → 0..15.  hex 아니면 -1. */
static INT8 sc_to_hex_nibble(UINT8 sc)
{
    if (sc >= 0x02 && sc <= 0x0A) return (INT8)(sc - 0x01);   /* 1..9 */
    if (sc == 0x0B)               return 0;                    /* 0 */
    switch (sc) {
    case 0x1E: return 10;   /* A */
    case 0x30: return 11;   /* B */
    case 0x2E: return 12;   /* C */
    case 0x20: return 13;   /* D */
    case 0x12: return 14;   /* E */
    case 0x21: return 15;   /* F */
    }
    return -1;
}

/* hex char → 0..15, invalid 면 -1. */
static INT32 hex_digit_char(UINT8 c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* hex digit 스캔코드 → 대문자 char, invalid 면 0. */
static char hex_scancode_to_char(UINT16 key)
{
    if (KBD_KEY_IS_E0(key)) return 0;
    UINT8 sc = (UINT8)(key & 0xFF);
    BOOLEAN shift = kbd_dev_is_pressed(0x2A) || kbd_dev_is_pressed(0x36);
    if (sc >= 0x02 && sc <= 0x0A) {
        if (shift) return 0;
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

/* view_start 부터 cursor_row 까지 decode 누적해 cursor 행의 linear 주소. */
static UINT64 cursor_address(void)
{
    UINT64 lin = ex_state.view_start;
    BOOLEAN d32 = ex_state.view_snap.cs_d_32;
    for (UINT32 i = 0; i < ex_state.cursor_row; i++) {
        UINT8 buf[15];
        guest_mem_read_bytes(lin, buf, 15);
        disasm_result_t r;
        disasm_one(buf, 15, lin, d32, &r);
        if (r.length == 0) r.length = 1;
        lin += r.length;
    }
    return lin;
}

/* cur_cell 의 hex 필드에 nibble 입력 + 다음 자리로 전진.  마지막 nibble
 * 도달 시 클램프 — 필드 경계는 사용자가 Enter/Esc 로 level 1 복귀 후
 * 화살표로 명시적 이동. */
static void edit_input_hex(UINT8 new_nibble)
{
    if (ex_state.cur_cell >= ex_state.cell_count) return;
    edit_cell_t *c = &ex_state.cells[ex_state.cur_cell];
    if (c->reg == REG_FLAGS) return;     /* hex 입력 → FLAGS 무시 */

    hex_write_nibble(c, ex_state.nibble_idx, new_nibble);

    if (ex_state.nibble_idx + 1 < c->width) ex_state.nibble_idx++;
    ex_state.dirty = TRUE;
}

/* cur_cell 의 hex 필드, 현재 nibble 을 delta 만큼 회전 (mod 16, 캐리 없음).
 * Nibble 위치에 따라 ±1 / ±0x10 / ±0x100 ... 자연스럽게 mapped. */
static void edit_spin_hex(INT8 delta)
{
    if (ex_state.cur_cell >= ex_state.cell_count) return;
    edit_cell_t *c = &ex_state.cells[ex_state.cur_cell];
    if (c->reg == REG_FLAGS) return;

    UINT32 nc;
    UINT64 v = cell_read_value(c, &nc);
    UINT32 shift = (nc - 1 - ex_state.nibble_idx) * 4;
    UINT8 cur = (UINT8)((v >> shift) & 0xF);
    hex_write_nibble(c, ex_state.nibble_idx, (UINT8)((cur + delta) & 0xF));
    ex_state.dirty = TRUE;
}

/* cur_cell 의 FLAGS bit 에 0/1/toggle 입력.  in-cell 머무름 — 인접 비트로
 * 이동은 사용자가 Enter/Esc 후 화살표로 명시적. */
static void edit_input_flag(INT8 op)        /* 0=clear, 1=set, -1=toggle */
{
    if (ex_state.cur_cell >= ex_state.cell_count) return;
    edit_cell_t *c = &ex_state.cells[ex_state.cur_cell];
    if (c->reg != REG_FLAGS) return;     /* FLAGS 입력 → hex 무시 */

    UINT8 cur_bit = (UINT8)((ex_state.snap.rflags >> flags_map[c->sub_idx].bit) & 1);
    UINT8 new_bit;
    if (op == 0)      new_bit = 0;
    else if (op == 1) new_bit = 1;
    else              new_bit = cur_bit ^ 1;

    flag_write_bit(c->sub_idx, new_bit);
    ex_state.dirty = TRUE;
}

/* draw_regs 가 normal 톤으로 다 그린 뒤 현재 cell 위에 cursor 강조.
 * 전체 필드는 항상 light_red bg + white fg (level 1/2 공통 — "여기 있다").
 * Level 2 일 땐 cursor nibble 한 칸만 light_cyan bg + black fg 로 보색
 * overlay ("이 자리를 수정 중").  같은 brightness tier 의 보색 쌍. */
static void draw_edit_cursor(surface_t *s)
{
    if (!ex_state.edit_mode || ex_state.cell_count == 0) return;
    if (ex_state.cur_cell >= ex_state.cell_count) return;
    const edit_cell_t *c = &ex_state.cells[ex_state.cur_cell];
    char chars[16];
    cell_chars(c, chars);
    for (UINT32 i = 0; i < c->width; i++) {
        ui_draw_char(s, (c->col + i) * UI_CELL_W, c->row * UI_CELL_H,
                     (UINT8)chars[i], CGA_WHITE, CGA_LIGHT_RED);
    }
    if (ex_state.cell_edit) {
        UINT32 i = ex_state.nibble_idx;
        if (i >= c->width) i = c->width - 1;
        ui_draw_char(s, (c->col + i) * UI_CELL_W, c->row * UI_CELL_H,
                     (UINT8)chars[i], CGA_BLACK, CGA_LIGHT_CYAN);
    }
}

static void draw_menubar(surface_t *s)
{
    layer3_topbar_begin(s);
    layer3_topbar_slot(s, 1, "E", "dit");
    layer3_topbar_slot(s, 7, "G", "o");
    /* Edit mode 활성 시 [Edit Mode] 라벨 — level 1/2 동일.  Cursor 색상
     * (red ↔ red+cyan overlay) 이 어떤 level 인지 충분히 알려줌. */
    if (ex_state.edit_mode) {
        ui_draw_string(s, 11, LAYER3_MENUBAR_ROW, "[Edit Mode]",
                       CGA_LIGHT_RED, UI_PAL_TOPBAR_BG);
    }
    layer3_topbar_title(s, "Execution State");
}

static void draw_outer_box(surface_t *s)
{
    layer3_body_box_full(s, BOX_TOP_ROW, BOX_BOT_ROW);
}

static void draw_dividers(surface_t *s)
{
    /* 수직 ║ — disasm vs regs/stack */
    UINT32 px_v = DIVIDER_COL * UI_CELL_W;
    for (UINT32 r = BODY_ROW_FIRST; r <= BODY_ROW_LAST; r++) {
        ui_draw_char(s, px_v, r * UI_CELL_H, 0xBA,
                     UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    }

    /* 외곽 박스 상/하단 ═ 가 ║ 와 만나는 지점은 ╦ / ╩ 으로 — 매끄럽게 연결. */
    ui_draw_char(s, px_v, BOX_TOP_ROW * UI_CELL_H, 0xCB,
                 UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);   /* ╦ */
    ui_draw_char(s, px_v, BOX_BOT_ROW * UI_CELL_H, 0xCA,
                 UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);   /* ╩ */

    /* 수평 ╠══╣ — regs vs stack (우측 패널 안에서) */
    UINT32 py_h = HSPLIT_ROW * UI_CELL_H;
    /* 좌단 = ║ 그대로 (외곽 ║ 와 만남), 우단도 ║ */
    /* 우측 패널 영역 col 47..78 가로 — col 47 의 ║ 는 ╠ 로, col 79 의
     * ║ 는 ╣ 로 변경 */
    ui_draw_char(s, DIVIDER_COL * UI_CELL_W, py_h, 0xCC,
                 UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);   /* ╠ */
    ui_draw_char(s, (UI_COLS - 1) * UI_CELL_W, py_h, 0xB9,
                 UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);   /* ╣ */
    for (UINT32 c = DIVIDER_COL + 1; c < UI_COLS - 1; c++) {
        ui_draw_char(s, c * UI_CELL_W, py_h, 0xCD,
                     UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    }
}

static void draw_hotkey_strip(surface_t *s)
{
    layer3_botbar_begin(s);
    layer3_botbar_slot(s, 1,  "F1",  "Help");
    layer3_botbar_slot(s, 10, "F10", "Menu");
    layer3_botbar_slot(s, 20, "G",   "Goto");
    layer3_botbar_slot(s, 28, "F2",  "Edit");
    layer3_botbar_esc_exit(s);
}

/* ================================================================== */
/* Render — disasm pane                                                */
/* ================================================================== */

/* 한 줄에 "XXXX:YYYY  HH HH HH HH  MNEMONIC ops" 까지.  46 cells 폭.
 * "029E:0000  CD 13 EB FE  JNC short +0A     " 식.
 *   addr (9) + 2 + bytes (12, max 4 bytes shown) + 2 + mnemonic+ops (~21)
 *
 * 두 ▶ marker: IP 행 = light_red, cursor 행 = light_cyan, 겹치면 yellow. */
static void draw_disasm(surface_t *s)
{
    UINT64 cs_base = ex_state.view_snap.cs_base;
    UINT64 ip_lin  = cs_base + ex_state.view_snap.rip;
    BOOLEAN d32    = ex_state.view_snap.cs_d_32;

    UINT64 lin = ex_state.view_start;
    for (UINT32 row_i = 0; row_i < DISASM_VIS_ROWS; row_i++) {
        UINT32 row = BODY_ROW_FIRST + row_i;

        /* 행 클리어 */
        ui_fill_rect(s, DISASM_X_FIRST * UI_CELL_W, row * UI_CELL_H,
                     DISASM_W * UI_CELL_W, UI_CELL_H, UI_PAL_BODY_BG);

        UINT8 buf[15];
        guest_mem_read_bytes(lin, buf, 15);

        disasm_result_t r;
        disasm_one(buf, 15, lin, d32, &r);
        if (r.length == 0) r.length = 1;   /* paranoia */

        /* ▶ marker — IP 와 cursor 각각 검사, 겹침은 yellow. */
        BOOLEAN is_ip     = (lin == ip_lin);
        BOOLEAN is_cursor = (row_i == ex_state.cursor_row);
        UINT32 col = DISASM_X_FIRST;
        if (is_ip || is_cursor) {
            UINT32 mark_fg;
            if (is_ip && is_cursor)  mark_fg = CGA_YELLOW;
            else if (is_ip)          mark_fg = CGA_LIGHT_RED;
            else                     mark_fg = CGA_LIGHT_CYAN;
            ui_draw_char(s, col * UI_CELL_W, row * UI_CELL_H,
                         0x10, mark_fg, UI_PAL_BODY_BG);
        }
        col++;

        /* Address — offset = linear - cs_base.  CS 밖 영역으로 스크롤하면
         * offset wrap 표시 — edge case 로 수용. */
        UINT64 cur_off = lin - cs_base;
        char addr_buf[16];
        UINT32 alen;
        if (d32) {
            alen = hex_fixed(cur_off & 0xFFFFFFFFULL, 8, addr_buf);
        } else {
            alen  = hex_fixed(ex_state.view_snap.cs_sel, 4, addr_buf);
            addr_buf[alen++] = ':';
            alen += hex_fixed(cur_off & 0xFFFFULL, 4, addr_buf + alen);
        }
        addr_buf[alen] = 0;
        ui_draw_string(s, col, row, addr_buf, UI_PAL_BODY_TEXT, UI_PAL_BODY_BG);
        col += alen + 2;

        /* Bytes — 총 4 슬롯 × 3 cell.  Length > 4 면 3 바이트 + ".." (마지막
         * 슬롯이 ellipsis).  Length <= 4 면 그대로 보여주고 남는 슬롯 패딩. */
        BOOLEAN ellipsis = (r.length > 4);
        UINT32 show_bytes = ellipsis ? 3 : r.length;
        for (UINT32 i = 0; i < show_bytes; i++) {
            char hb[3];
            hex_fixed(buf[i], 2, hb);
            hb[2] = 0;
            ui_draw_string(s, col, row, hb, UI_PAL_BODY_DIM, UI_PAL_BODY_BG);
            col += 3;
        }
        if (ellipsis) {
            ui_draw_string(s, col, row, "..", UI_PAL_BODY_DIM, UI_PAL_BODY_BG);
            col += 3;
        } else {
            col += (4 - show_bytes) * 3;   /* pad */
        }
        col += 1;   /* gap */

        /* Mnemonic + operands — Zydis Intel format (uppercase, "MOV  AH, 02h"). */
        UINT32 max_mnem = DISASM_X_LAST - col + 1;
        UINT32 drawn = 0;
        for (UINT32 i = 0; r.text[i] && drawn < max_mnem; i++) {
            char c = r.text[i];
            if ((UINT8)c < 0x20) c = '.';
            ui_draw_char(s, (col + drawn) * UI_CELL_W, row * UI_CELL_H,
                         (UINT8)c, UI_PAL_BODY_TEXT, UI_PAL_BODY_BG);
            drawn++;
        }

        lin += r.length;
    }
}

/* ================================================================== */
/* Render — regs pane                                                  */
/* ================================================================== */

/* "AX=0000  BX=0000" 한 줄.  16-bit / 32-bit 자동. */
static void draw_reg_pair(surface_t *s, UINT32 row,
                          const char *n1, UINT64 v1,
                          const char *n2, UINT64 v2,
                          BOOLEAN show_64bit_width)
{
    UINT32 col = RIGHT_X_FIRST + 1;
    UINT32 digits = show_64bit_width ? 8 : 4;
    UINT32 widthN = show_64bit_width ? 3 : 2;   /* "EAX" vs "AX" length */

    char buf[16];
    UINT32 i = str_copy_n(buf, sizeof(buf), n1);
    buf[i++] = '=';
    i += hex_fixed(v1, digits, buf + i);
    buf[i] = 0;
    ui_draw_string(s, col, row, buf, UI_PAL_BODY_TEXT, UI_PAL_BODY_BG);
    col += widthN + 1 + digits + 2;   /* name + '=' + digits + 2 spaces */

    if (n2) {
        i = str_copy_n(buf, sizeof(buf), n2);
        buf[i++] = '=';
        i += hex_fixed(v2, digits, buf + i);
        buf[i] = 0;
        ui_draw_string(s, col, row, buf, UI_PAL_BODY_TEXT, UI_PAL_BODY_BG);
    }
}

static void draw_flags_line(surface_t *s, UINT32 row, UINT64 rflags)
{
    /* 9 비트: OF DF IF TF SF ZF AF PF CF, set 만 글자, clear '-'. */
    static const struct { UINT8 bit; char ch; } map[] = {
        {11, 'O'}, {10, 'D'}, {9, 'I'}, {8, 'T'},
        { 7, 'S'}, { 6, 'Z'}, { 4, 'A'}, { 2, 'P'}, { 0, 'C'},
    };
    char buf[12];
    UINT32 i = 0;
    for (UINT32 k = 0; k < sizeof(map) / sizeof(map[0]); k++) {
        buf[i++] = (rflags & (1ULL << map[k].bit)) ? map[k].ch : '-';
    }
    buf[i] = 0;

    UINT32 col = RIGHT_X_FIRST + 1;
    ui_draw_string(s, col, row, "FLAGS  ", UI_PAL_BODY_TEXT, UI_PAL_BODY_BG);
    ui_draw_string(s, col + 7, row, buf, UI_PAL_BODY_TEXT, UI_PAL_BODY_BG);
}

static void draw_mode_banner(surface_t *s, UINT32 row)
{
    const char *txt;
    switch (ex_state.mode) {
    case EXEC_MODE_REAL_16: txt = "Mode: 16-bit Real";      break;
    case EXEC_MODE_PROT_16: txt = "Mode: 16-bit Protected"; break;
    case EXEC_MODE_PROT_32: txt = "Mode: 32-bit Protected"; break;
    default:                txt = "Mode: ?";                break;
    }
    ui_draw_string(s, RIGHT_X_FIRST + 1, row, txt,
                   UI_PAL_BODY_TEXT, UI_PAL_BODY_BG);
}

static void draw_regs(surface_t *s)
{
    BOOLEAN d32 = ex_state.snap.cs_d_32;
    const exec_snap_t *S = &ex_state.snap;

    /* Mode banner */
    draw_mode_banner(s, REGS_ROW_FIRST);

    /* GP regs — 16-bit 4 줄 (AX/BX/CX/DX/SI/DI/BP/SP) 또는
     * 32-bit 4 줄 (EAX/EBX/ECX/EDX/ESI/EDI/EBP/ESP) — 한 줄 2 reg. */
    UINT32 r = REGS_ROW_FIRST + 2;
    if (d32) {
        draw_reg_pair(s, r++,   "EAX", S->rax, "EBX", S->rbx, TRUE);
        draw_reg_pair(s, r++,   "ECX", S->rcx, "EDX", S->rdx, TRUE);
        draw_reg_pair(s, r++,   "ESI", S->rsi, "EDI", S->rdi, TRUE);
        draw_reg_pair(s, r++,   "EBP", S->rbp, "ESP", S->rsp, TRUE);
    } else {
        draw_reg_pair(s, r++,   "AX", S->rax & 0xFFFF, "BX", S->rbx & 0xFFFF, FALSE);
        draw_reg_pair(s, r++,   "CX", S->rcx & 0xFFFF, "DX", S->rdx & 0xFFFF, FALSE);
        draw_reg_pair(s, r++,   "SI", S->rsi & 0xFFFF, "DI", S->rdi & 0xFFFF, FALSE);
        draw_reg_pair(s, r++,   "BP", S->rbp & 0xFFFF, "SP", S->rsp & 0xFFFF, FALSE);
    }

    /* 세그먼트 selector — 항상 16-bit. 4 cell hex. */
    {
        char buf[32];
        UINT32 col = RIGHT_X_FIRST + 1;
        UINT32 i;
        i = str_copy_n(buf, sizeof(buf), "CS=");
        i += hex_fixed(S->cs_sel, 4, buf + i);
        buf[i++] = ' '; buf[i++] = ' ';
        i += str_copy_n(buf + i, sizeof(buf) - i, "DS=");
        i += hex_fixed(S->ds_sel, 4, buf + i);
        buf[i] = 0;
        ui_draw_string(s, col, r++, buf, UI_PAL_BODY_TEXT, UI_PAL_BODY_BG);

        i = str_copy_n(buf, sizeof(buf), "ES=");
        i += hex_fixed(S->es_sel, 4, buf + i);
        buf[i++] = ' '; buf[i++] = ' ';
        i += str_copy_n(buf + i, sizeof(buf) - i, "SS=");
        i += hex_fixed(S->ss_sel, 4, buf + i);
        buf[i] = 0;
        ui_draw_string(s, col, r++, buf, UI_PAL_BODY_TEXT, UI_PAL_BODY_BG);

        if (d32) {
            i = str_copy_n(buf, sizeof(buf), "FS=");
            i += hex_fixed(S->fs_sel, 4, buf + i);
            buf[i++] = ' '; buf[i++] = ' ';
            i += str_copy_n(buf + i, sizeof(buf) - i, "GS=");
            i += hex_fixed(S->gs_sel, 4, buf + i);
            buf[i] = 0;
            ui_draw_string(s, col, r++, buf, UI_PAL_BODY_TEXT, UI_PAL_BODY_BG);
        }
    }

    /* IP / FLAGS — 남은 행 안에 들어가면 그림 */
    if (r <= REGS_ROW_LAST) {
        char buf[16];
        UINT32 col = RIGHT_X_FIRST + 1;
        UINT32 i;
        if (d32) {
            i = str_copy_n(buf, sizeof(buf), "EIP=");
            i += hex_fixed(S->rip & 0xFFFFFFFFULL, 8, buf + i);
        } else {
            i = str_copy_n(buf, sizeof(buf), "IP=");
            i += hex_fixed(S->rip & 0xFFFFULL, 4, buf + i);
        }
        buf[i] = 0;
        ui_draw_string(s, col, r++, buf, UI_PAL_BODY_TEXT, UI_PAL_BODY_BG);
    }
    if (r <= REGS_ROW_LAST) {
        draw_flags_line(s, r++, S->rflags);
    }
}

/* ================================================================== */
/* Render — stack pane                                                 */
/* ================================================================== */

static void draw_stack(surface_t *s)
{
    BOOLEAN d32 = ex_state.view_snap.cs_d_32;
    UINT64 sp_base = ex_state.view_snap.ss_base;
    UINT64 sp = ex_state.view_snap.rsp;
    /* 실주소 = ss_base + sp.  16-bit 환경에선 ss_base = sel<<4, sp 는 16-bit.
     * 32-bit 환경에선 ss_base + 32-bit ESP. */
    if (!d32) sp &= 0xFFFFULL;

    /* 헤더 "SS:SP  XXXX:YYYY" 또는 "SS:ESP XXXX:YYYYYYYY" */
    {
        char buf[32];
        UINT32 col = RIGHT_X_FIRST + 1;
        UINT32 i;
        i = str_copy_n(buf, sizeof(buf), d32 ? "SS:ESP " : "SS:SP  ");
        i += hex_fixed(ex_state.view_snap.ss_sel, 4, buf + i);
        buf[i++] = ':';
        if (d32) i += hex_fixed(sp, 8, buf + i);
        else     i += hex_fixed(sp, 4, buf + i);
        buf[i] = 0;
        ui_draw_string(s, col, STACK_ROW_FIRST, buf,
                       UI_PAL_BODY_TEXT, UI_PAL_BODY_BG);
    }

    /* Stack entries — STACK_VIS_ROWS - 2 entries (헤더 + 한 줄 빈칸). */
    UINT32 entry_size = d32 ? 4 : 2;
    UINT32 max_entries = STACK_VIS_ROWS - 2;
    for (UINT32 i = 0; i < max_entries; i++) {
        UINT32 row = STACK_ROW_FIRST + 2 + i;
        UINT64 addr = sp + i * entry_size;
        if (d32) addr &= 0xFFFFFFFFULL; else addr &= 0xFFFFULL;

        UINT64 lin = sp_base + addr;
        char buf[24];
        UINT32 j = 0;
        if (d32) {
            j += hex_fixed(addr, 8, buf + j);
        } else {
            j += hex_fixed(addr, 4, buf + j);
        }
        buf[j++] = ':';
        buf[j++] = ' ';

        if (d32) {
            UINT32 v = guest_mem_read32(lin);
            j += hex_fixed(v, 8, buf + j);
        } else {
            UINT16 v = guest_mem_read16(lin);
            j += hex_fixed(v, 4, buf + j);
        }
        buf[j] = 0;
        ui_draw_string(s, RIGHT_X_FIRST + 1, row, buf,
                       UI_PAL_BODY_TEXT, UI_PAL_BODY_BG);
    }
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
    draw_dividers(s);
    draw_disasm(s);
    draw_regs(s);
    draw_stack(s);
    draw_edit_cursor(s);    /* edit mode 일 때만 — regs 위에 cursor 셀 invert */
    draw_hotkey_strip(s);
    draw_dropdowns(s);      /* 메뉴 활성 시 본문 위에 overlay */
    draw_goto_modal(s);     /* 최후 — Goto modal 이 메뉴/본문 위에 */

    s->used.x = 0;
    s->used.y = 0;
    s->used.w = UI_COLS * UI_CELL_W;
    s->used.h = UI_ROWS * UI_CELL_H;
    s->dirty  = s->used;
}

/* ================================================================== */
/* Key handling                                                        */
/* ================================================================== */

/* F5 — "Jump to IP".  snap_capture 가 vCPU 재읽기 + view_start 를 현재 IP 로
 * 리셋 + cursor_row=0 + fwd_hist clear.  Layer 3 동작 중 vCPU 는 정지 상태라
 * 재읽기 자체는 사실상 no-op, 의미 있는 효과는 disasm view 가 IP 행으로
 * 복귀하는 것.  스트립에는 노출 안 함 — 메뉴 (Go > Jump to IP) 에서만 광고. */
static void on_jump_to_ip(void)
{
    snap_capture();
    ex_state.dirty = TRUE;
}

/* F1 — General Help.  Setup F1 / Host Log F1 과 같은 컨셉-중심 톤: 두 마커
 * 의 의미 + Edit 모드의 라이브 커밋 + Ctrl+Z 안전망 + snapshot/F5 관계만.
 * 키 목록은 보텀바 + Edit/Go 드롭다운 shortcut 표시가 책임. */
static void show_help(void)
{
    static const char *const help_lines[] = {
        "",
        "Execution State shows the CPU's current",
        "instruction stream, register file, and stack.",
        "",
        "Two arrows mark rows in the disassembly:",
        "  red    - the next instruction (IP)",
        "  cyan   - the cursor (you move this)",
        "  yellow - both arrows on the same row",
        "",
        "Edit mode (F2) lets you change registers,",
        "flags, and stack words.  Edits apply",
        "immediately; Ctrl+Z undoes them.",
        "",
        "The view is a snapshot taken at app entry.",
        "F5 jumps the disasm back to IP.",
    };
    ui_modal_info_lines("General Help", help_lines,
                        sizeof(help_lines) / sizeof(help_lines[0]),
                        UI_MODAL_LINES_LEFT);
    ex_state.dirty = TRUE;
}

/* Layer 3 (Execution State 앱) 종료 직전 호출 — undo 비어있지 않으면
 * Apply/Discard/Cancel 모달.  편집 모드 자체의 토글에서는 호출 안 함 (변경분은
 * vCPU 에 즉시 적용되므로 edit_mode on/off 는 단순 UI 토글).  modal 응답은
 * ui_exec_tick 에서 처리.  반환 TRUE = 모달 띄움 (caller 는 종료 보류),
 * FALSE = 그대로 종료 가능. */
static BOOLEAN maybe_confirm_app_exit(void)
{
    if (ex_state.undo_count == 0) return FALSE;
    if (ex_state.pending_exit_confirm) return TRUE;      /* 이미 떠 있음 */
    ui_modal_3way("Execution State",
                  "Apply changes before exit?",
                  "Apply", "Discard", "Cancel");
    ex_state.pending_exit_confirm = TRUE;
    return TRUE;
}

/* ================================================================== */
/* Dropdown menu — F10 또는 menubar 라벨 클릭으로 진입.  Cascade 없음.    */
/* memview 의 dd_* 패턴을 거의 그대로 미러 (mv_state → ex_state).         */
/* ================================================================== */

typedef enum { DD_ACTION = 0, DD_SEPARATOR } dd_kind_t;

typedef struct {
    dd_kind_t    kind;
    const char  *label;
    const char  *label_alt;          /* NULL — 동적 라벨 미사용 */
    BOOLEAN    (*is_alt)(void);      /* 〃 */
    const char  *shortcut;           /* NULL 가능 */
    void       (*on_activate)(void);
} dd_item_t;

typedef struct {
    const dd_item_t *items;
    UINT8            n_items;
    UINT32           label_col;      /* menubar 라벨 시작 col */
} dd_menu_t;

/* F2 토글 본체 — 키 핸들러와 메뉴 항목이 같이 호출.  cell-edit 중이었으면
 * 트랜잭션 종료 처리. */
static void exec_toggle_edit_mode(void)
{
    if (ex_state.edit_mode) {
        if (ex_state.cell_edit) cell_edit_finish();
        ex_state.edit_mode = FALSE;
        disasm_view_sync_on_exit();
    } else {
        edit_cells_build();
        ex_state.cur_cell  = 0;
        ex_state.nibble_idx = 0;
        ex_state.edit_mode = TRUE;
        ex_state.cell_edit = FALSE;
    }
    ex_state.dirty = TRUE;
}

static void dd_act_edit_toggle(void) { exec_toggle_edit_mode(); }

static void dd_act_undo(void)
{
    if (ex_state.undo_count == 0) {
        ui_toast_show("Nothing to undo");
        return;
    }
    undo_one();
}

static void dd_act_discard_all(void)
{
    if (ex_state.undo_count == 0) {
        ui_toast_show("Nothing to discard");
        return;
    }
    undo_all();
    disasm_view_sync_on_exit();
    ui_toast_show("All edits discarded");
}

static void dd_act_jump_to_ip(void) { on_jump_to_ip(); }

/* ---------------- Goto Address modal ---------------- */

/* prompt_goto — 모달 진입, 현재 cursor 가 가리키는 linear 주소 prefill. */
static void prompt_goto(void)
{
    ex_state.goto_active  = TRUE;
    ex_state.goto_seg_off = !ex_state.view_snap.cs_d_32;
    ex_state.goto_field   = 0;

    UINT64 cur_lin = cursor_address();

    if (ex_state.goto_seg_off) {
        /* 16-bit: 현재 CS 와 (linear - cs_base) 로 분해. */
        UINT16 seg = ex_state.view_snap.cs_sel;
        UINT64 off = cur_lin - ex_state.view_snap.cs_base;
        UINT16 off16 = (UINT16)(off & 0xFFFF);

        char *b = ex_state.goto_buf[0];
        for (INT32 i = 3; i >= 0; i--) {
            UINT8 nib = (UINT8)((seg >> (i * 4)) & 0xF);
            *b++ = (char)(nib < 10 ? '0' + nib : 'A' + nib - 10);
        }
        ex_state.goto_buf[0][4] = 0;
        ex_state.goto_len[0] = 4; ex_state.goto_cur[0] = 4; ex_state.goto_max[0] = 4;

        b = ex_state.goto_buf[1];
        for (INT32 i = 3; i >= 0; i--) {
            UINT8 nib = (UINT8)((off16 >> (i * 4)) & 0xF);
            *b++ = (char)(nib < 10 ? '0' + nib : 'A' + nib - 10);
        }
        ex_state.goto_buf[1][4] = 0;
        ex_state.goto_len[1] = 4; ex_state.goto_cur[1] = 4; ex_state.goto_max[1] = 4;
    } else {
        /* 32-bit: linear 8-digit. */
        UINT32 v = (UINT32)cur_lin;
        char *b = ex_state.goto_buf[0];
        for (INT32 i = 7; i >= 0; i--) {
            UINT8 nib = (UINT8)((v >> (i * 4)) & 0xF);
            *b++ = (char)(nib < 10 ? '0' + nib : 'A' + nib - 10);
        }
        ex_state.goto_buf[0][8] = 0;
        ex_state.goto_len[0] = 8; ex_state.goto_cur[0] = 8; ex_state.goto_max[0] = 8;
        ex_state.goto_len[1] = ex_state.goto_cur[1] = 0;
        ex_state.goto_max[1] = 0;
        ex_state.goto_buf[1][0] = 0;
    }
    ex_state.dirty = TRUE;
}

/* goto_commit — Enter 시 입력 파싱 → view_start 점프. */
static void goto_commit(void)
{
    UINT64 linear = 0;

    if (ex_state.goto_seg_off) {
        if (ex_state.goto_len[0] == 0 || ex_state.goto_len[1] == 0) {
            ui_toast_show("Goto: empty field");
            return;
        }
        UINT32 sv = 0, ov = 0;
        for (UINT32 i = 0; i < ex_state.goto_len[0]; i++)
            sv = (sv << 4) | (UINT32)hex_digit_char((UINT8)ex_state.goto_buf[0][i]);
        for (UINT32 i = 0; i < ex_state.goto_len[1]; i++)
            ov = (ov << 4) | (UINT32)hex_digit_char((UINT8)ex_state.goto_buf[1][i]);
        linear = ((UINT64)sv << 4) + ov;
    } else {
        if (ex_state.goto_len[0] == 0) {
            ui_toast_show("Goto: empty field");
            return;
        }
        UINT64 v = 0;
        for (UINT32 i = 0; i < ex_state.goto_len[0]; i++)
            v = (v << 4) | (UINT64)hex_digit_char((UINT8)ex_state.goto_buf[0][i]);
        linear = v;
    }

    if (linear >= ((UINT64)g_guest_num_pages << GUEST_PAGE_SHIFT)) {
        ui_toast_show("Goto: address beyond RAM");
        return;
    }

    /* disasm 뷰 점프 — F5 와 동일 효과 (cursor 0행, history clear). */
    ex_state.view_start     = linear;
    ex_state.cursor_row     = 0;
    ex_state.fwd_hist_count = 0;
    ex_state.goto_active    = FALSE;
    ex_state.dirty          = TRUE;
}

static void goto_handle_key(UINT16 key)
{
    UINT8 f = ex_state.goto_field;

    if (KBD_KEY_IS_E0(key)) {
        UINT8 sc = (UINT8)(key & 0xFF);
        switch (sc) {
        case 0x4B:                                       /* ← */
            if (ex_state.goto_cur[f] > 0) {
                ex_state.goto_cur[f]--;
                ex_state.dirty = TRUE;
            } else if (ex_state.goto_seg_off && f == 1) {
                ex_state.goto_field = 0;
                ex_state.goto_cur[0] = ex_state.goto_len[0];
                ex_state.dirty = TRUE;
            }
            return;
        case 0x4D:                                       /* → */
            if (ex_state.goto_cur[f] < ex_state.goto_len[f]) {
                ex_state.goto_cur[f]++;
                ex_state.dirty = TRUE;
            } else if (ex_state.goto_seg_off && f == 0) {
                ex_state.goto_field = 1;
                ex_state.goto_cur[1] = 0;
                ex_state.dirty = TRUE;
            }
            return;
        case 0x47:                                       /* Home */
            ex_state.goto_cur[f] = 0;
            ex_state.dirty = TRUE;
            return;
        case 0x4F:                                       /* End */
            ex_state.goto_cur[f] = ex_state.goto_len[f];
            ex_state.dirty = TRUE;
            return;
        case 0x53:                                       /* Del */
            if (ex_state.goto_cur[f] < ex_state.goto_len[f]) {
                for (UINT8 i = ex_state.goto_cur[f]; i < ex_state.goto_len[f] - 1; i++)
                    ex_state.goto_buf[f][i] = ex_state.goto_buf[f][i + 1];
                ex_state.goto_len[f]--;
                ex_state.goto_buf[f][ex_state.goto_len[f]] = 0;
                ex_state.dirty = TRUE;
            }
            return;
        default: return;
        }
    }

    UINT8 sc = (UINT8)(key & 0xFF);
    if (sc == 0x01) {                                    /* Esc */
        ex_state.goto_active = FALSE;
        ex_state.dirty = TRUE;
        return;
    }
    if (sc == 0x1C) {                                    /* Enter */
        goto_commit();
        return;
    }
    if (sc == 0x0F && ex_state.goto_seg_off) {           /* Tab — field 토글 */
        ex_state.goto_field = (UINT8)(1 - ex_state.goto_field);
        ex_state.dirty = TRUE;
        return;
    }
    if (sc == 0x0E) {                                    /* Backspace */
        if (ex_state.goto_cur[f] > 0) {
            for (UINT8 i = ex_state.goto_cur[f] - 1; i < ex_state.goto_len[f] - 1; i++)
                ex_state.goto_buf[f][i] = ex_state.goto_buf[f][i + 1];
            ex_state.goto_len[f]--;
            ex_state.goto_cur[f]--;
            ex_state.goto_buf[f][ex_state.goto_len[f]] = 0;
            ex_state.dirty = TRUE;
        } else if (ex_state.goto_seg_off && f == 1) {
            ex_state.goto_field = 0;
            ex_state.goto_cur[0] = ex_state.goto_len[0];
            ex_state.dirty = TRUE;
        }
        return;
    }

    char ch = hex_scancode_to_char(key);
    if (ch && ex_state.goto_len[f] < ex_state.goto_max[f]) {
        for (UINT8 i = ex_state.goto_len[f]; i > ex_state.goto_cur[f]; i--)
            ex_state.goto_buf[f][i] = ex_state.goto_buf[f][i - 1];
        ex_state.goto_buf[f][ex_state.goto_cur[f]] = ch;
        ex_state.goto_len[f]++;
        ex_state.goto_cur[f]++;
        ex_state.goto_buf[f][ex_state.goto_len[f]] = 0;
        ex_state.dirty = TRUE;
    }
}

static void dd_act_goto(void) { prompt_goto(); }

static const dd_item_t edit_items[] = {
    { DD_ACTION,    "Edit Mode",   NULL, NULL, "F2",     dd_act_edit_toggle },
    { DD_SEPARATOR, NULL,          NULL, NULL, NULL,     NULL               },
    { DD_ACTION,    "Undo",        NULL, NULL, "Ctrl+Z", dd_act_undo        },
    { DD_ACTION,    "Discard All", NULL, NULL, NULL,     dd_act_discard_all },
};

static const dd_item_t go_items[] = {
    { DD_ACTION, "Jump to IP",       NULL, NULL, "F5", dd_act_jump_to_ip },
    { DD_ACTION, "Goto Address...",  NULL, NULL, "G",  dd_act_goto       },
};

static const dd_menu_t dd_main[DD_N_MAIN] = {
    { edit_items, 4, 1 },
    { go_items,   2, 7 },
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

static BOOLEAN dd_is_open(void) { return ex_state.dd_state == DD_OPEN; }

static void dd_open(UINT8 menu_idx)
{
    if (menu_idx >= DD_N_MAIN) return;
    ex_state.dd_state    = DD_OPEN;
    ex_state.dd_menu_idx = menu_idx;
    ex_state.dd_item_idx = dd_first_selectable(&dd_main[menu_idx]);
    ex_state.dirty = TRUE;
}

static void dd_close(void)
{
    ex_state.dd_state = DD_CLOSED;
    ex_state.dirty = TRUE;
}

static void dd_move(INT32 delta)
{
    const dd_menu_t *menu = &dd_main[ex_state.dd_menu_idx];
    INT32 n = menu->n_items;
    INT32 i = ex_state.dd_item_idx;
    while (1) {
        i += delta;
        if (i < 0 || i >= n) return;
        if (menu->items[i].kind == DD_SEPARATOR) continue;
        ex_state.dd_item_idx = (UINT8)i;
        ex_state.dirty = TRUE;
        return;
    }
}

static void dd_switch_menu(UINT8 dst)
{
    if (dst >= DD_N_MAIN) return;
    ex_state.dd_menu_idx = dst;
    ex_state.dd_item_idx = dd_first_selectable(&dd_main[dst]);
    ex_state.dirty = TRUE;
}

static void dd_activate_current(void)
{
    const dd_menu_t *menu = &dd_main[ex_state.dd_menu_idx];
    const dd_item_t *it = &menu->items[ex_state.dd_item_idx];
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
            if (ex_state.dd_menu_idx > 0)
                dd_switch_menu(ex_state.dd_menu_idx - 1);
            return;
        case 0x4D:                                                   /* → */
            if (ex_state.dd_menu_idx + 1 < DD_N_MAIN)
                dd_switch_menu(ex_state.dd_menu_idx + 1);
            return;
        case 0x47: {                                                 /* Home */
            const dd_menu_t *m = &dd_main[ex_state.dd_menu_idx];
            ex_state.dd_item_idx = dd_first_selectable(m);
            ex_state.dirty = TRUE;
            return;
        }
        case 0x4F: {                                                 /* End */
            const dd_menu_t *m = &dd_main[ex_state.dd_menu_idx];
            ex_state.dd_item_idx = dd_last_selectable(m);
            ex_state.dirty = TRUE;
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
    const dd_menu_t *m = &dd_main[ex_state.dd_menu_idx];
    UINT32 box_y = LAYER3_MENUBAR_ROW + 1;
    dd_draw_menu(s, m, m->label_col, box_y, ex_state.dd_item_idx);
}

/* ---------------- Goto modal — draw ---------------- */

#define GOTO_BOX_W   40
#define GOTO_BOX_H   8

static void draw_goto_modal_chrome(surface_t *s, UINT32 *out_box_x, UINT32 *out_box_y)
{
    UINT32 box_x = (UI_COLS - GOTO_BOX_W) / 2;
    UINT32 box_y = (UI_ROWS - GOTO_BOX_H) / 2;

    /* 그림자 */
    ui_fill_rect(s, (box_x + 1) * UI_CELL_W, (box_y + GOTO_BOX_H) * UI_CELL_H,
                 GOTO_BOX_W * UI_CELL_W, UI_CELL_H, CGA_DARK_GRAY);
    ui_fill_rect(s, (box_x + GOTO_BOX_W) * UI_CELL_W, (box_y + 1) * UI_CELL_H,
                 UI_CELL_W, GOTO_BOX_H * UI_CELL_H, CGA_DARK_GRAY);

    /* 본체 + 더블라인 frame */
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
    ui_fill_rect(s, fx * UI_CELL_W, fy * UI_CELL_H,
                 fw * UI_CELL_W, UI_CELL_H, CGA_LIGHT_GRAY);

    UINT32 max = ex_state.goto_max[idx];
    UINT32 text_x = fx + (fw - max) / 2;
    UINT32 len = ex_state.goto_len[idx];
    UINT32 cur = ex_state.goto_cur[idx];

    for (UINT32 i = 0; i < max; i++) {
        UINT8 ch = (i < len) ? (UINT8)ex_state.goto_buf[idx][i] : ' ';
        BOOLEAN at_cursor = focused && (i == cur);
        UINT32 fg = at_cursor ? CGA_LIGHT_GRAY : CGA_BLACK;
        UINT32 bg = at_cursor ? CGA_BLACK      : CGA_LIGHT_GRAY;
        ui_draw_char(s, (text_x + i) * UI_CELL_W, fy * UI_CELL_H, ch, fg, bg);
    }
}

static void draw_goto_modal(surface_t *s)
{
    if (!ex_state.goto_active) return;

    UINT32 box_x, box_y;
    draw_goto_modal_chrome(s, &box_x, &box_y);

    const char *prompt = ex_state.goto_seg_off
                       ? "Enter address (seg:off):"
                       : "Enter linear address:";
    UINT32 plen = ui_strwidth_cells(prompt);
    UINT32 px = box_x + (GOTO_BOX_W - plen) / 2;
    ui_draw_string(s, px, box_y + 3, prompt, UI_PAL_BODY_TEXT, UI_PAL_BODY_BG);

    UINT32 fy = box_y + 4;
    if (ex_state.goto_seg_off) {
        UINT32 field_w = 8;
        UINT32 total_w = field_w + 3 + field_w;
        UINT32 left_x  = box_x + (GOTO_BOX_W - total_w) / 2;
        UINT32 right_x = left_x + field_w + 3;
        draw_goto_field(s, left_x, fy, field_w, 0, ex_state.goto_field == 0);
        ui_draw_string(s, left_x + field_w + 1, fy, ":",
                       UI_PAL_BODY_TEXT, UI_PAL_BODY_BG);
        draw_goto_field(s, right_x, fy, field_w, 1, ex_state.goto_field == 1);
    } else {
        UINT32 field_w = 12;
        UINT32 fx = box_x + (GOTO_BOX_W - field_w) / 2;
        draw_goto_field(s, fx, fy, field_w, 0, TRUE);
    }
}

/* menubar 라벨 hit-test — Edit col 1..4, Go col 7..8.  (E_dit = 4 char,
 * G_o = 2 char.) */
static UINT8 hit_test_menubar(INT32 px, INT32 py)
{
    INT32 y0 = (INT32)(LAYER3_MENUBAR_ROW * UI_CELL_H);
    INT32 y1 = y0 + (INT32)UI_CELL_H;
    if (py < y0 || py >= y1 || px < 0) return 0xFF;
    INT32 cx = px / (INT32)UI_CELL_W;
    if (cx >= 1 && cx <= 4) return 0;
    if (cx >= 7 && cx <= 8) return 1;
    return 0xFF;
}

static INT32 hit_test_dropdown(INT32 px, INT32 py)
{
    if (!dd_is_open()) return -1;
    const dd_menu_t *m = &dd_main[ex_state.dd_menu_idx];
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

void ui_exec_handle_key(UINT16 key, BOOLEAN down)
{
    if (!down) return;

    /* Goto modal 활성 시 모든 키를 goto_handle_key 로 (최우선). */
    if (ex_state.goto_active) {
        goto_handle_key(key);
        return;
    }

    /* Dropdown 활성 시 모든 키를 dd_handle_key 로. */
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
        UINT8 code = KBD_KEY_CODE(key);
        if (!ex_state.edit_mode) {
            /* Disasm cursor 이동 + edge 에서 스크롤.  PgUp/PgDn 은 한 줄
             * 오버랩 (DISASM_VIS_ROWS-1 = 20) 만큼 ↑/↓ 반복. */
            if (code == 0x48) {                                  /* ↑ */
                if (ex_state.cursor_row > 0) ex_state.cursor_row--;
                else                          disasm_scroll_up();
                ex_state.dirty = TRUE;
                return;
            }
            if (code == 0x50) {                                  /* ↓ */
                if (ex_state.cursor_row + 1 < DISASM_VIS_ROWS) ex_state.cursor_row++;
                else                                           disasm_scroll_down();
                ex_state.dirty = TRUE;
                return;
            }
            if (code == 0x49) {                                  /* PgUp */
                for (UINT32 i = 0; i < DISASM_VIS_ROWS - 1; i++) {
                    if (ex_state.cursor_row > 0) ex_state.cursor_row--;
                    else                          disasm_scroll_up();
                }
                ex_state.dirty = TRUE;
                return;
            }
            if (code == 0x51) {                                  /* PgDn */
                for (UINT32 i = 0; i < DISASM_VIS_ROWS - 1; i++) {
                    if (ex_state.cursor_row + 1 < DISASM_VIS_ROWS) ex_state.cursor_row++;
                    else                                           disasm_scroll_down();
                }
                ex_state.dirty = TRUE;
                return;
            }
            return;  /* Left/Right 등 그 외 무시 */
        }
        if (ex_state.cell_edit) {
            /* Level 2 — 화살표가 값 수정.  Hex 는 Left/Right nibble 이동,
             * FLAGS 는 Up/Down 토글.  필드 이동은 level 1 에서만. */
            edit_cell_t *c = &ex_state.cells[ex_state.cur_cell];
            if (c->reg == REG_FLAGS) {
                if (code == 0x48 || code == 0x50) {   /* ↑ / ↓ */
                    edit_input_flag(-1);
                }
                return;
            }
            if (code == 0x4B) {                       /* ← */
                if (ex_state.nibble_idx > 0) {
                    ex_state.nibble_idx--; ex_state.dirty = TRUE;
                }
                return;
            }
            if (code == 0x4D) {                       /* → */
                if (ex_state.nibble_idx + 1 < c->width) {
                    ex_state.nibble_idx++; ex_state.dirty = TRUE;
                }
                return;
            }
            if (code == 0x48) { edit_spin_hex(+1); return; }   /* ↑ nibble +1 mod 16 */
            if (code == 0x50) { edit_spin_hex(-1); return; }   /* ↓ nibble -1 mod 16 */
            return;
        }

        /* Level 1 — 필드 nav. */
        switch (code) {
        case 0x4B:                                                   /* ← */
            if (ex_state.cur_cell > 0) {
                ex_state.cur_cell--; ex_state.nibble_idx = 0; ex_state.dirty = TRUE;
            }
            return;
        case 0x4D:                                                   /* → */
            if (ex_state.cur_cell + 1 < ex_state.cell_count) {
                ex_state.cur_cell++; ex_state.nibble_idx = 0; ex_state.dirty = TRUE;
            }
            return;
        case 0x48: edit_move_vert(-1); return;                       /* ↑ */
        case 0x50: edit_move_vert(+1); return;                       /* ↓ */
        default: return;
        }
    }

    UINT8 sc = (UINT8)(key & 0xFF);

    /* Ctrl+Z — cell-edit 중일 땐 abort (현재 트랜잭션 시작 시 orig 복원 +
     * cell_edit FALSE, undo entry 안 쌓음).  그 외엔 한 트랜잭션 pop. */
    if (sc == 0x2C /* Z */ && kbd_dev_is_pressed(0x1D /* Left Ctrl */)) {
        if (ex_state.cell_edit) {
            if (ex_state.cur_cell < ex_state.cell_count) {
                const edit_cell_t *c = &ex_state.cells[ex_state.cur_cell];
                commit_cell_value(c, (UINT64)ex_state.cell_edit_orig_val);
            }
            ex_state.cell_edit = FALSE;
            disasm_view_sync_on_exit();
            ex_state.dirty = TRUE;
            return;
        }
        if (ex_state.undo_count > 0) {
            undo_one();
        } else {
            ui_toast_show("Nothing to undo");
        }
        return;
    }

    /* Level 2 (cell_edit) — hex 디지트 또는 FLAGS 0/1 입력. */
    if (ex_state.edit_mode && ex_state.cell_edit) {
        edit_cell_t *c = &ex_state.cells[ex_state.cur_cell];
        if (c->reg == REG_FLAGS) {
            if (sc == 0x0B) { edit_input_flag( 0); return; }      /* '0' clear */
            if (sc == 0x02) { edit_input_flag( 1); return; }      /* '1' set */
        } else {
            INT8 n = sc_to_hex_nibble(sc);
            if (n >= 0) { edit_input_hex((UINT8)n); return; }
        }
        /* fall-through — Enter/F2/F5 등 기타 핫키는 아래 switch 에서 처리. */
    }

    switch (sc) {
    case 0x1C:                                                       /* Enter */
        if (!ex_state.edit_mode) return;
        if (ex_state.cell_edit) {
            /* Level 2 → 1.  Cell-edit 트랜잭션 종료 — orig 와 다르면 undo
             * push, sync 로 disasm/stack 갱신. */
            cell_edit_finish();
            disasm_view_sync_on_exit();
        } else {
            cell_edit_begin();
        }
        ex_state.dirty = TRUE;
        return;
    case 0x3C:                                                       /* F2 */
        /* exec_toggle_edit_mode 가 진입/종료 + sync + dirty 모두 처리. */
        exec_toggle_edit_mode();
        return;
    case 0x3F: on_jump_to_ip(); return;  /* F5 — Go > Jump to IP */
    case 0x2D:                          /* X — Alt-X 만 Exit */
        if (kbd_dev_is_pressed(0x38)) {
            /* Edit 중이었으면 자동 종료 (cell-edit 트랜잭션도 finalize).
             * 그 후 undo 있으면 confirm modal, 없으면 즉시 exit. */
            if (ex_state.edit_mode) {
                if (ex_state.cell_edit) cell_edit_finish();
                ex_state.edit_mode = FALSE;
                disasm_view_sync_on_exit();
            }
            if (!maybe_confirm_app_exit()) {
                ex_state.exit_request = UI_EXEC_EXIT_SETUP;
            }
            ex_state.dirty = TRUE;
        }
        return;
    case 0x22:                          /* G — Goto Address */
        prompt_goto();
        return;
    case 0x3B:                          /* F1 — General Help */
        show_help();
        return;
    default:
        return;
    }
}

/* ================================================================== */
/* Public API                                                          */
/* ================================================================== */

void ui_exec_enter(void)
{
    ex_state.exit_request         = UI_EXEC_EXIT_NONE;
    ex_state.edit_mode            = FALSE;
    ex_state.cell_edit            = FALSE;
    ex_state.cell_count           = 0;
    ex_state.cur_cell             = 0;
    ex_state.nibble_idx           = 0;
    ex_state.undo_count           = 0;
    ex_state.pending_exit_confirm = FALSE;
    ex_state.dd_state             = DD_CLOSED;
    ex_state.goto_active          = FALSE;
    snap_capture();
    render();
    ex_state.dirty = FALSE;
    serial_print("[ui-exec] enter\n");
}

void ui_exec_leave(void)
{
    ex_state.dirty        = FALSE;
    ex_state.exit_request = UI_EXEC_EXIT_NONE;
    serial_print("[ui-exec] leave\n");
}

BOOLEAN ui_exec_handle_escape(void)
{
    /* Goto modal 활성 시 그것부터 닫음. */
    if (ex_state.goto_active) {
        ex_state.goto_active = FALSE;
        ex_state.dirty = TRUE;
        return TRUE;
    }
    /* Esc 캐스케이드: level 2 → level 1 → edit_mode off → app exit.  매 단계
     * 한 칸씩 back-out.  Modal 은 app exit 시점에서만, edit_mode 토글에서는
     * 안 띄움. */
    if (ex_state.edit_mode) {
        if (ex_state.cell_edit) {
            cell_edit_finish();
            disasm_view_sync_on_exit();
            ex_state.dirty = TRUE;
            return TRUE;
        }
        /* Level 1 → edit_mode off (silent). */
        ex_state.edit_mode = FALSE;
        disasm_view_sync_on_exit();
        ex_state.dirty = TRUE;
        return TRUE;
    }
    /* View mode → app exit 시도.  Undo 있으면 confirm modal (Esc 소비),
     * 없으면 FALSE 반환 → caller 가 Layer 3 pop. */
    if (maybe_confirm_app_exit()) return TRUE;
    return FALSE;
}

void ui_exec_tick(void)
{
    /* App exit confirm 응답 처리.  Modal 떴을 시점엔 이미 edit_mode 가 off
     * 라서 sync 는 필요 없음 — undo 처리 + exit_request 만 결정. */
    if (ex_state.pending_exit_confirm && !ui_modal_is_visible()) {
        ex_state.pending_exit_confirm = FALSE;
        if (!ui_modal_was_cancelled()) {
            UINT8 b = ui_modal_button_idx();
            if (b == 0) {                  /* Apply */
                ex_state.undo_count = 0;
                ex_state.exit_request = UI_EXEC_EXIT_SETUP;
            } else if (b == 1) {           /* Discard */
                undo_all();
                ex_state.exit_request = UI_EXEC_EXIT_SETUP;
            }
            /* b == 2 (Cancel) = no-op, app 에 머무름 */
        }
        ex_state.dirty = TRUE;
    }
    if (ex_state.dirty) {
        render();
        ex_state.dirty = FALSE;
    }
}

ui_exec_exit_t ui_exec_consume_exit_request(void)
{
    ui_exec_exit_t r = ex_state.exit_request;
    ex_state.exit_request = UI_EXEC_EXIT_NONE;
    return r;
}

void ui_exec_handle_hover(INT32 px, INT32 py)
{
    /* Dropdown 열려있으면 hover 가 항목 highlight 이동. */
    if (dd_is_open()) {
        INT32 idx = hit_test_dropdown(px, py);
        if (idx >= 0 && ex_state.dd_item_idx != (UINT8)idx) {
            ex_state.dd_item_idx = (UINT8)idx;
            ex_state.dirty = TRUE;
        }
        return;
    }
    (void)px; (void)py;
}

BOOLEAN ui_exec_handle_click(INT32 px, INT32 py, UINT8 button)
{
    /* Goto modal 활성 — 우클릭 = dismiss, 그 외 흡수. */
    if (ex_state.goto_active) {
        if (button == 1) {
            ex_state.goto_active = FALSE;
            ex_state.dirty = TRUE;
        }
        (void)px; (void)py;
        return TRUE;
    }

    /* Dropdown 활성 — 박스 안 항목 클릭 = activate, menubar 라벨 클릭 =
     * switch / toggle close, 그 외 / 우클릭 = 닫기 (모두 흡수). */
    if (dd_is_open()) {
        if (button == 0) {
            INT32 row = hit_test_dropdown(px, py);
            if (row >= 0) {
                ex_state.dd_item_idx = (UINT8)row;
                dd_activate_current();
                return TRUE;
            }
            UINT8 mb = hit_test_menubar(px, py);
            if (mb != 0xFF) {
                if (mb == ex_state.dd_menu_idx) dd_close();
                else                            dd_switch_menu(mb);
                return TRUE;
            }
            dd_close();
            return TRUE;
        }
        dd_close();
        return TRUE;
    }

    /* 좌클릭 — menubar 라벨이면 dd_open. */
    if (button == 0) {
        UINT8 mb = hit_test_menubar(px, py);
        if (mb != 0xFF) {
            dd_open(mb);
            return TRUE;
        }
    }

    /* 우클릭 = Esc 와 동일 cascade.  cell-edit → level 1 → edit_mode off →
     * app exit (undo 있으면 modal).  handle_escape 가 cascade 다 처리, 반환값
     * 그대로 사용 — TRUE = 소비, FALSE = caller 가 Layer 3 pop. */
    if (button == 1) {
        return ui_exec_handle_escape();
    }
    return TRUE;
}
