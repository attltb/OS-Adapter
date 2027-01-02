/*
 * ui_picker.c — Stage 4 Phase B (control model rev. 2026-05-06).
 *
 * 외형은 docs/host/DESIGN-HYPERVISOR-UI.md §파일 선택기 + Turbo Vision in-border
 * title.  네비게이션은 Setup 컨벤션 (↑↓ = stop 사이 이동, Enter = 컨트롤
 * 활성, 그 안에서 ↑↓ = 항목 이동) 에 맞춰 정렬:
 *
 *   stop 선형 흐름:  VOLUME → LIST(FILES↔DIRS) → FILTER → BUTTONS(OK↔CANCEL)
 *
 *   ↑↓: 현재 row 안에서 vertical 이동 (LIST 안에서는 sel 이동, panel 끝
 *       에서 vertical 이웃 stop 으로 leak).
 *   ←→: 현재 row 안에서 lateral 이동.  edge 에서는 prev/next stop 으로
 *       leak (FILES → 의 ← = VOLUME, DIRS 의 → = FILTER, FILTER 첫 라디오
 *       의 ← = LIST, FILTER 끝 라디오 의 → = OK, OK 의 ← = FILTER 등).
 *   Enter: 현재 stop 활성.
 *           VOLUME: 드롭다운 열기.  내부 ↑↓ 픽 → Enter 확정 + 닫힘.
 *           FILES: 파일 픽 (= OK).
 *           DIRS: descend (".." 면 up).
 *           FILTER: highlight 위치를 실제 라디오로 적용 + reload.
 *           OK: 파일 픽.
 *           CANCEL: 취소.
 *   Esc: 항상 취소 (드롭다운 열림 중엔 드롭다운만 닫힘).
 *   Backspace: up dir (informal, footer 미표기).
 *
 * Dual-pane 보존: lateral panel 전환 시 sel 보존.  active panel = 라이트
 * 시안 bg, inactive panel sel = 라이트 그레이 bg (preservation 시각화).
 */

#include "ui/ui_picker.h"
#include "ui/ui_modal.h"
#include "ui/ui_draw.h"
#include "ui/ui_toast.h"
#include "driver/kbd_dev.h"
#include "tools/host_disk.h"
#include <stdio.h>      /* snprintf */
#include <stdlib.h>     /* getenv — OSA_INSTALL */
#include <sys/stat.h>   /* the install folder by device + inode */

#define PICKER_SCREEN_COLS   80
#define PICKER_SCREEN_ROWS   25

#define PICKER_BOX_W  70
#define PICKER_BOX_H  18

#define PICKER_BOX_CX  ((PICKER_SCREEN_COLS - PICKER_BOX_W) / 2)
#define PICKER_BOX_CY  ((PICKER_SCREEN_ROWS - PICKER_BOX_H) / 2)

/* Volume 행.  라벨은 LIST 프레임 좌측 │ 와 같은 col 에 정렬. */
#define VOL_ROW         (PICKER_BOX_CY + 1)
#define VOL_LABEL_COL   (PICKER_BOX_CX + 3)
#define VOL_BRACKET_L   (VOL_LABEL_COL + 8)
#define VOL_VALUE_COL   (VOL_BRACKET_L + 1)
#define VOL_VALUE_W     (PICKER_BOX_W - 17)
#define VOL_MARKER_COL  (VOL_VALUE_COL + VOL_VALUE_W)
#define VOL_BRACKET_R   (VOL_MARKER_COL + 1)

/* Path. */
#define PATH_ROW        (PICKER_BOX_CY + 2)
#define PATH_LABEL_COL  (PICKER_BOX_CX + 3)
#define PATH_VALUE_COL  (PATH_LABEL_COL + 6)
#define PATH_VALUE_W    (PICKER_BOX_W - 5 - 6)

/* Dual list. */
#define LIST_TOP_ROW    (PICKER_BOX_CY + 4)
#define LIST_FIRST_ROW  (PICKER_BOX_CY + 5)
#define LIST_VISIBLE    8
#define LIST_BOT_ROW    (PICKER_BOX_CY + 13)

#define LIST_FRAME_L    (PICKER_BOX_CX + 3)
#define FILES_INNER     (PICKER_BOX_CX + 4)
#define FILES_INNER_W   30
#define LIST_CENTER     (PICKER_BOX_CX + 34)
#define DIRS_INNER      (PICKER_BOX_CX + 35)
#define DIRS_INNER_W    31
#define LIST_FRAME_R    (PICKER_BOX_CX + 66)

#define FILES_SIZE_W    8

/* Filter. */
#define FLT_ROW         (PICKER_BOX_CY + 15)
#define FLT_LABEL_COL   (PICKER_BOX_CX + 3)
#define FLT_FIRST_COL   (FLT_LABEL_COL + 8)
#define FLT_OPT_W       16

/* Buttons. */
#define BTN_ROW         (PICKER_BOX_CY + 16)
#define BTN_OK_TEXT     "[  OK  ]"
#define BTN_OK_W        8
#define BTN_CANCEL_TEXT "[ Cancel ]"
#define BTN_CANCEL_W    10
#define BTN_EJECT_TEXT  "[ Eject Current Image ]"
#define BTN_CLEAR_TEXT  "[  Use Built-in ROM   ]"      /* same width — a ROM pick (PICKER_FILTER_ROM) when the build has one (§rom-ask) */
#define BTN_DEFLT_TEXT  "[    Remove Image     ]"      /* same width — an image pick: back to (none) */
#define BTN_EDID_TEXT   "[   Clear EDID File   ]"      /* same width — an EDID pick: back to the default model */
static BOOLEAN g_img_ctx;
static BOOLEAN g_edid_ctx;
static BOOLEAN g_rom_ctx;
#define BTN_EJECT_W     23
#define BTN_GAP         5

#define TITLE_MAX  63
#define PICKER_MAX_FILES   128
#define PICKER_MAX_DIRS     64
#define PICKER_MAX_BC_SEGS  12

#define DROP_VISIBLE   8

#define FOCUS_VOLUME  0
#define FOCUS_PATH    1
#define FOCUS_FILES   2
#define FOCUS_DIRS    3
#define FOCUS_FILTER  4
#define FOCUS_EJECT   5    /* 미디어 있을 때만 활성 (picker.has_media) */
#define FOCUS_OK      6
#define FOCUS_CANCEL  7

static struct {
    BOOLEAN active;
    char    title[TITLE_MAX + 1];
    UINT8   filter;            /* 실제 적용된 라디오 (reload 의 기준) */
    UINT8   filter_highlight;  /* FILTER focus 시 ←→ cursor 위치 (valid_filters 인덱스) */
    UINT8   valid_filters[PICKER_FILTER_COUNT]; /* 컨텍스트별 노출 라디오 */
    UINT8   valid_count;
    UINT16   trigger;
    UINT8   focus;
    UINT8   last_list_panel;   /* FOCUS_FILES / FOCUS_DIRS — 복귀 기준 */
    UINT8   path_highlight;    /* PATH focus 시 ←→ cursor 위치 (segment idx) */

    /* Volume. */
    UINT32       vol_count;
    UINT32       vol_selected;
    UINT32       vol_active;
    fs_volume_t *cur_vol;

    /* Volume 드롭다운 — 열림/닫힘 + 내부 sel/scroll. */
    BOOLEAN      vol_dropdown_open;
    UINT32       vol_dropdown_sel;
    UINT32       vol_dropdown_scroll;

    /* 현재 디렉토리 — 항상 '/' 시작 + '/' 끝남. */
    char    cur_path[FS_NAME_MAX];

    /* Files / Dirs 패널.  ".." 가짜 항목은 dirs[0]. */
    fs_dirent_t files[PICKER_MAX_FILES];
    UINT32      file_count;
    UINT32      file_selected;
    UINT32      file_scroll;

    fs_dirent_t dirs[PICKER_MAX_DIRS];
    UINT32      dir_count;
    UINT32      dir_selected;
    UINT32      dir_scroll;

    /* Breadcrumb hit-test 캐시. */
    struct {
        UINT8 col_start;
        UINT8 col_end;
        UINT8 segments_to_keep;
    } bc[PICKER_MAX_BC_SEGS];
    UINT8 bc_count;

    /* Eject 가능 여부 — open 시 initial_ref[0] != 0 (= 슬롯에 미디어
     * 현재 로드됨) 면 TRUE.  FALSE 일 땐 Eject 버튼 자체를 그리지 않고
     * focus chain 에서도 제외한다. */
    BOOLEAN has_media;

    /* §save-picker — choosing a FOLDER to make a new file in: OK / Enter (on a file
     * too) returns the folder being shown (result path ends in '/'); the caller asks
     * for the name.  The listed files are there to show what is already taken. */
    BOOLEAN save_mode;

    /* Result. */
    BOOLEAN result_pending;
    BOOLEAN result_cancelled;
    BOOLEAN result_ejected;
    UINTN   result_volume_idx;
    char    result_path[FS_NAME_MAX];
} picker;

/* ================================================================== */
/* String / path helpers                                               */
/* ================================================================== */

static UINTN s_len(const char *s)
{
    UINTN n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

static UINTN s_app(char *dst, UINTN cap, const char *src)
{
    if (!dst || cap == 0) return 0;
    UINTN n = 0;
    while (dst[n] && n + 1 < cap) n++;
    while (src && *src && n + 1 < cap) dst[n++] = *src++;
    dst[n] = 0;
    return n;
}

static UINTN s_app_uint(char *dst, UINTN cap, UINT64 v)
{
    char rev[24]; UINTN k = 0;
    if (v == 0) { rev[k++] = '0'; }
    else while (v && k < sizeof(rev)) { rev[k++] = '0' + (v % 10); v /= 10; }
    char buf[25]; UINTN i = 0;
    while (k--) buf[i++] = rev[k];
    buf[i] = 0;
    return s_app(dst, cap, buf);
}

static UINTN s_app_size(char *dst, UINTN cap, UINT64 bytes)
{
    UINT64 mb = bytes / (1024ULL * 1024);
    if (mb < 1024) {
        s_app_uint(dst, cap, mb);
        return s_app(dst, cap, " MB");
    }
    UINT64 gb = mb / 1024;
    s_app_uint(dst, cap, gb);
    return s_app(dst, cap, " GB");
}

static void fmt_file_size(char *out, UINTN cap, UINT64 bytes)
{
    if (out && cap) out[0] = 0;
    if (bytes < 1024ULL) {
        s_app_uint(out, cap, bytes);
        s_app(out, cap, " B");
        return;
    }
    UINT64 kb = bytes / 1024ULL;
    if (kb < 1024) {
        s_app_uint(out, cap, kb);
        s_app(out, cap, " KB");
        return;
    }
    UINT64 mb = kb / 1024;
    if (mb < 1024) {
        s_app_uint(out, cap, mb);
        s_app(out, cap, " MB");
        return;
    }
    UINT64 gb = mb / 1024;
    s_app_uint(out, cap, gb);
    s_app(out, cap, " GB");
}

static void str_copy(char *dst, UINTN cap, const char *src)
{
    if (!dst || cap == 0) return;
    UINTN i = 0;
    if (src) {
        while (src[i] && i < cap - 1) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = 0;
}

static void path_push(char *buf, UINTN cap, const char *name)
{
    UINTN n = 0;
    while (buf[n]) n++;
    if (n == 0 || buf[n - 1] != '/') {
        if (n + 1 < cap) { buf[n++] = '/'; buf[n] = 0; }
    }
    UINTN i = 0;
    while (name[i] && n + 1 < cap) buf[n++] = name[i++];
    if (n + 1 < cap) { buf[n++] = '/'; buf[n] = 0; }
    buf[n] = 0;
}

static void path_pop(char *buf)
{
    UINTN n = 0;
    while (buf[n]) n++;
    if (n == 0) { buf[0] = '/'; buf[1] = 0; return; }
    if (buf[n - 1] == '/') n--;
    while (n > 0 && buf[n - 1] != '/') n--;
    if (n == 0) { buf[0] = '/'; buf[1] = 0; return; }
    buf[n] = 0;
}

static BOOLEAN path_at_root(const char *buf)
{
    return buf[0] == '/' && buf[1] == 0;
}

/* segment 개수 — root [/] 가 항상 1 segment, "/A/" 면 2, "/A/B/" 면 3. */
static UINT32 path_segment_count(const char *buf)
{
    UINT32 n = 1;  /* root */
    if (*buf == '/') buf++;
    while (*buf) {
        const char *seg = buf;
        while (*buf && *buf != '/') buf++;
        if (buf > seg) n++;
        if (*buf == '/') buf++;
    }
    return n;
}

static void path_truncate_to(char *buf, UINTN cap, UINT32 keep)
{
    if (cap < 2) return;
    if (keep == 0) {
        buf[0] = '/'; buf[1] = 0;
        return;
    }
    UINT32 found = 0;
    UINTN i = 0;
    if (buf[i] == '/') i++;
    while (buf[i]) {
        while (buf[i] && buf[i] != '/') i++;
        found++;
        if (buf[i] == '/') i++;
        if (found >= keep) break;
    }
    if (i == 0) { buf[0] = '/'; buf[1] = 0; return; }
    if (i + 1 < cap) {
        if (buf[i - 1] != '/') { buf[i++] = '/'; }
    }
    buf[i] = 0;
}

/* ================================================================== */
/* Filter                                                              */
/* ================================================================== */

static char to_lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? c + 32 : c;
}

static BOOLEAN ext_in_list(const char *name, const char *list)
{
    INTN dot = -1;
    INTN i = 0;
    while (name[i]) { if (name[i] == '.') dot = i; i++; }
    if (dot < 0) return FALSE;

    char ext[12]; UINTN el = 0;
    INTN k = dot + 1;
    while (name[k] && el < sizeof(ext) - 1) {
        ext[el++] = to_lower(name[k]);
        k++;
    }
    ext[el] = 0;

    const char *p = list;
    while (*p) {
        const char *start = p;
        while (*p && *p != ' ') p++;
        UINTN seg_len = (UINTN)(p - start);
        if (seg_len == el) {
            BOOLEAN match = TRUE;
            for (UINTN j = 0; j < seg_len; j++)
                if (start[j] != ext[j]) { match = FALSE; break; }
            if (match) return TRUE;
        }
        while (*p == ' ') p++;
    }
    return FALSE;
}

static BOOLEAN ext_is_number(const char *name)      /* three digits (a board BIOS's revision) */
{
    UINTN n = 0;
    while (name[n]) n++;
    if (n < 5 || name[n - 4] != '.') return FALSE;
    for (UINTN i = n - 3; i < n; i++) if (name[i] < '0' || name[i] > '9') return FALSE;
    return TRUE;
}

static BOOLEAN file_passes_filter(const char *name, UINT8 filter)
{
    switch (filter) {
    case PICKER_FILTER_ISO_CD:
        /* Mountable extensions only.  Sidecar data files (.bin / .mdf /
         * .img — .img is ambiguous, kept since some raw ISOs are named
         * .img; one that belongs to a .cue / .ccd / .mds set is dropped
         * afterwards, §cd-set) and the unsupported .toc sidecar are hidden —
         * picking them standalone would fall through to cd_backend_
         * create_image with a 2048-byte sector_count assumption,
         * misinterpreting raw 2352-byte frames.  Users navigate to and
         * pick the metadata file (.cue / .mds / .ccd), which then
         * resolves its sibling data file internally. */
        return ext_in_list(name, "iso cue mds ccd img");
    case PICKER_FILTER_FLOPPY:
        return ext_in_list(name, "ima img vfd flp");
    case PICKER_FILTER_DISK:
        return ext_in_list(name, "img");
    case PICKER_FILTER_ROM:
        return ext_in_list(name, "rom bin raw vbi awd ami bio") || ext_is_number(name);   /* Award updates: 0402.001 */
    case PICKER_FILTER_IMAGE:
        return ext_in_list(name, "bmp");
    case PICKER_FILTER_EDID:
        return ext_in_list(name, "bin edid dat raw");
    case PICKER_FILTER_ALL:
    default:
        return TRUE;
    }
}

static const char *filter_name(UINT8 f)
{
    switch (f) {
    case PICKER_FILTER_ISO_CD: return "CD Image";
    case PICKER_FILTER_FLOPPY: return "Floppy";
    case PICKER_FILTER_DISK:   return "Disk Image";
    case PICKER_FILTER_ALL:    return "All";
    case PICKER_FILTER_ROM:    return "ROM";
    case PICKER_FILTER_IMAGE:  return "BMP Image";
    case PICKER_FILTER_EDID:   return "EDID";
    }
    return "?";
}

/* 호출 컨텍스트별 노출 라디오 결정.  CD 슬롯에서 Floppy, Floppy 슬롯에서
 * CD Image 는 의미 없어 미노출.  All 은 항상 포함 (진단 / 비표준 확장자
 * 회피). */
static void build_valid_filters(UINT8 ctx)
{
    picker.valid_count = 0;
    switch (ctx) {
    case PICKER_FILTER_ISO_CD:
        picker.valid_filters[picker.valid_count++] = PICKER_FILTER_ISO_CD;
        picker.valid_filters[picker.valid_count++] = PICKER_FILTER_ALL;
        break;
    case PICKER_FILTER_FLOPPY:
        picker.valid_filters[picker.valid_count++] = PICKER_FILTER_FLOPPY;
        picker.valid_filters[picker.valid_count++] = PICKER_FILTER_ALL;
        break;
    case PICKER_FILTER_DISK:
        picker.valid_filters[picker.valid_count++] = PICKER_FILTER_DISK;
        picker.valid_filters[picker.valid_count++] = PICKER_FILTER_ALL;
        break;
    case PICKER_FILTER_ROM:
        picker.valid_filters[picker.valid_count++] = PICKER_FILTER_ROM;
        picker.valid_filters[picker.valid_count++] = PICKER_FILTER_ALL;
        break;
    case PICKER_FILTER_IMAGE:
        picker.valid_filters[picker.valid_count++] = PICKER_FILTER_IMAGE;
        picker.valid_filters[picker.valid_count++] = PICKER_FILTER_ALL;
        break;
    case PICKER_FILTER_EDID:
        picker.valid_filters[picker.valid_count++] = PICKER_FILTER_EDID;
        picker.valid_filters[picker.valid_count++] = PICKER_FILTER_ALL;
        break;
    case PICKER_FILTER_ALL:
    default:
        picker.valid_filters[picker.valid_count++] = PICKER_FILTER_ISO_CD;
        picker.valid_filters[picker.valid_count++] = PICKER_FILTER_FLOPPY;
        picker.valid_filters[picker.valid_count++] = PICKER_FILTER_ALL;
        break;
    }
}

/* 현재 picker.filter 가 valid_filters 안에서 몇 번째 인덱스인지. */
static UINT8 filter_idx_of(UINT8 f)
{
    for (UINT8 i = 0; i < picker.valid_count; i++)
        if (picker.valid_filters[i] == f) return i;
    return 0;
}

/* ================================================================== */
/* Volume / directory life cycle                                       */
/* ================================================================== */

static INTN cmp_dirent_name(const fs_dirent_t *a, const fs_dirent_t *b)
{
    UINTN i = 0;
    while (a->name[i] && b->name[i]) {
        char ca = to_lower(a->name[i]);
        char cb = to_lower(b->name[i]);
        if (ca != cb) return (INTN)(UINT8)ca - (INTN)(UINT8)cb;
        i++;
    }
    if (a->name[i]) return 1;
    if (b->name[i]) return -1;
    return 0;
}

/* arr[start..count) 에 대해 알파벳 case-insensitive insertion sort. */
static void sort_dirents(fs_dirent_t *arr, UINT32 start, UINT32 count)
{
    if (count <= start + 1) return;
    for (UINT32 i = start + 1; i < count; i++) {
        fs_dirent_t key = arr[i];
        UINT32 j = i;
        while (j > start && cmp_dirent_name(&arr[j - 1], &key) > 0) {
            arr[j] = arr[j - 1];
            j--;
        }
        arr[j] = key;
    }
}

static void picker_unmount(void)
{
    if (picker.cur_vol) {
        fs_volume_close(picker.cur_vol);
        picker.cur_vol = NULL;
    }
    picker.vol_active = (UINT32)-1;
    picker.file_count = 0;
    picker.file_selected = 0;
    picker.file_scroll = 0;
    picker.dir_count = 0;
    picker.dir_selected = 0;
    picker.dir_scroll = 0;
}

/* Is the folder being listed OS Adapter's install folder ($OSA_INSTALL)?  Compared by
 * device + inode: the Picker may reach the same volume through a mount of its own. */
static BOOLEAN dir_is_install_folder(void)
{
    const char *inst = getenv("OSA_INSTALL");
    struct stat a, b;
    char host[1024];
    if (!inst || !*inst || !picker.cur_vol || stat(inst, &a) != 0) return FALSE;
    const char *mp = fs_volume_host_root(picker.cur_vol);
    if (!mp || !mp[0]) return FALSE;
    snprintf(host, sizeof host, "%s%s%s", mp, picker.cur_path[0] == '/' ? "" : "/", picker.cur_path);
    if (stat(host, &b) != 0) return FALSE;
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

/* DESIGN-INSTALL-LAYOUT.md: the install folder's own parts stay out of the Picker —
 * boot/ (kernel · assets) · manager/ (the Manager's and the user's settings) ·
 * machines/ (the other machines; this one is the «Machine Folder» volume).  disks/
 * stays: the user's images (the «Disk Pool» volume shows the same). */
static BOOLEAN install_part_hidden(const char *name)
{
    return !strcmp(name, "boot") || !strcmp(name, "manager") || !strcmp(name, "machines");
}

/* §cd-set — a multi-file CD set (game.cue + game.img · game.ccd + game.img +
 * game.sub · game.mds + game.mdf) is ONE disc: the CD filter shows only its
 * descriptor.  Picking the data file alone mounts it as a plain 2048-byte image
 * (raw 2352 frames misread · no audio tracks · no subchannel), and seeing both
 * left the user guessing which one to pick.  Hidden: an .img / .iso that shares
 * its base name with a .cue / .ccd / .mds here, and whatever a .cue's FILE
 * lines name (any base name).  «All» still lists everything. */
static BOOLEAN name_eq_ci(const char *a, const char *b)
{
    while (*a && *b) { if (to_lower(*a) != to_lower(*b)) return FALSE; a++; b++; }
    return *a == *b;
}
static BOOLEAN base_eq_ci(const char *a, const char *b)   /* names minus their last extension */
{
    const char *da = 0, *db = 0;
    for (const char *p = a; *p; p++) if (*p == '.') da = p;
    for (const char *p = b; *p; p++) if (*p == '.') db = p;
    if (!da || !db || da - a != db - b) return FALSE;
    for (INTN i = 0; i < da - a; i++) if (to_lower(a[i]) != to_lower(b[i])) return FALSE;
    return TRUE;
}
static void hide_cd_set_members(void)
{
    static BOOLEAN hide[PICKER_MAX_FILES];
    for (UINT32 i = 0; i < picker.file_count; i++) hide[i] = FALSE;
    for (UINT32 i = 0; i < picker.file_count; i++) {
        const char *dn = picker.files[i].name;
        if (!ext_in_list(dn, "cue ccd mds")) continue;
        for (UINT32 j = 0; j < picker.file_count; j++)
            if (j != i && ext_in_list(picker.files[j].name, "img iso") && base_eq_ci(dn, picker.files[j].name))
                hide[j] = TRUE;
        if (!ext_in_list(dn, "cue")) continue;
        char path[FS_NAME_MAX];
        snprintf(path, sizeof path, "%s%s%s", picker.cur_path,
                 picker.cur_path[0] && picker.cur_path[strlen(picker.cur_path) - 1] == '/' ? "" : "/", dn);
        fs_file_t *f = NULL;
        if (EFI_ERROR(fs_file_open(picker.cur_vol, path, &f)) || !f) continue;
        static char text[16 * 1024 + 1];
        UINTN got = 0;
        if (EFI_ERROR(fs_file_read(f, 0, text, sizeof text - 1, &got))) got = 0;
        fs_file_close(f);
        text[got] = 0;
        for (char *ln = text; *ln; ) {          /* FILE "name" TYPE  |  FILE name TYPE */
            char *e = ln; while (*e && *e != '\n') e++;
            char *p = ln; while (*p == ' ' || *p == '\t') p++;
            if (to_lower(p[0]) == 'f' && to_lower(p[1]) == 'i' && to_lower(p[2]) == 'l' &&
                to_lower(p[3]) == 'e' && (p[4] == ' ' || p[4] == '\t')) {
                p += 5; while (*p == ' ' || *p == '\t') p++;
                char nm[FS_NAME_MAX]; UINTN k = 0;
                if (*p == '"') { p++; while (p < e && *p != '"' && k + 1 < sizeof nm) nm[k++] = *p++; }
                else while (p < e && *p != ' ' && *p != '\t' && *p != '\r' && k + 1 < sizeof nm) nm[k++] = *p++;
                nm[k] = 0;
                for (UINT32 j = 0; j < picker.file_count; j++)
                    if (j != i && k && name_eq_ci(nm, picker.files[j].name)) hide[j] = TRUE;
            }
            ln = *e ? e + 1 : e;
        }
    }
    UINT32 n = 0;
    for (UINT32 i = 0; i < picker.file_count; i++)
        if (!hide[i]) picker.files[n++] = picker.files[i];
    picker.file_count = n;
}

static void reload_entries(void)
{
    picker.file_count = 0;
    picker.file_selected = 0;
    picker.file_scroll = 0;
    picker.dir_count = 0;
    picker.dir_selected = 0;
    picker.dir_scroll = 0;
    if (!picker.cur_vol) return;

    if (!path_at_root(picker.cur_path) && picker.dir_count < PICKER_MAX_DIRS) {
        fs_dirent_t *e = &picker.dirs[picker.dir_count++];
        e->name[0] = '.'; e->name[1] = '.'; e->name[2] = 0;
        e->size_bytes = 0;
        e->is_dir = TRUE;
    }

    fs_dir_t *d = NULL;
    if (EFI_ERROR(fs_dir_open(picker.cur_vol, picker.cur_path, &d)))
        return;
    BOOLEAN at_install = dir_is_install_folder();
    while (1) {
        fs_dirent_t e;
        if (EFI_ERROR(fs_dir_read(d, &e))) break;
        if (e.is_dir) {
            if (at_install && install_part_hidden(e.name)) continue;
            if (picker.dir_count < PICKER_MAX_DIRS)
                picker.dirs[picker.dir_count++] = e;
        } else {
            if (!file_passes_filter(e.name, picker.filter)) continue;
            if (picker.file_count < PICKER_MAX_FILES)
                picker.files[picker.file_count++] = e;
        }
    }
    fs_dir_close(d);
    if (picker.filter == PICKER_FILTER_ISO_CD) hide_cd_set_members();   /* §cd-set */

    /* 알파벳 정렬 (case-insensitive).  Dirs 의 ".." 는 index 0 에 고정
     * 주입되었으면 정렬 대상에서 제외해 항상 첫 줄에 보이게. */
    UINT32 dir_sort_start = 0;
    if (picker.dir_count > 0
        && picker.dirs[0].name[0] == '.'
        && picker.dirs[0].name[1] == '.'
        && picker.dirs[0].name[2] == 0) {
        dir_sort_start = 1;
    }
    sort_dirents(picker.dirs, dir_sort_start, picker.dir_count);
    sort_dirents(picker.files, 0, picker.file_count);

    /* path 변경 (descend / ascend / jump) 후 path_highlight 를 last
     * segment (현재 폴더) 로 reset.  PATH stop 진입 시 자연스러운 시작점. */
    {
        UINT32 segs = path_segment_count(picker.cur_path);
        picker.path_highlight = (segs > 0) ? (UINT8)(segs - 1) : 0;
    }
}

/* Map a picker visible index → real fs_volume index.  All persistent
 * APIs (fs_volume_open / format_ref / get_info) take the real index;
 * the picker stores visible indices everywhere internally so dropdown
 * scrolling and selection ignore hidden entries (META). */
static UINTN visible_to_real(UINT32 visible_idx)
{
    UINTN real = (UINTN)-1;
    fs_volume_get_visible(visible_idx, &real, NULL);
    return real;
}

/* Reverse mapping — used when seeding the picker from a persisted ref.
 * Returns (UINT32)-1 if `real_idx` is hidden or out of range. */
static UINT32 real_to_visible(UINTN real_idx)
{
    UINTN n = fs_volume_count();
    if (real_idx >= n) return (UINT32)-1;
    fs_volume_info_t info;
    if (EFI_ERROR(fs_volume_get_info(real_idx, &info)) || info.hidden)
        return (UINT32)-1;
    UINT32 seen = 0;
    for (UINTN i = 0; i < real_idx; i++) {
        fs_volume_info_t vi;
        if (!EFI_ERROR(fs_volume_get_info(i, &vi)) && !vi.hidden) seen++;
    }
    return seen;
}

/* Split a full path "/dir1/dir2/file.ext" into dir part "/dir1/dir2/"
 * (with trailing slash, matching path_push convention) and basename
 * "file.ext".  Either output may be NULL. */
static void split_dir_basename(const char *full,
                               char *dir, UINTN dir_cap,
                               char *base, UINTN base_cap)
{
    if (dir && dir_cap)   { dir[0]  = '/'; if (dir_cap  > 1) dir[1]  = 0; }
    if (base && base_cap) base[0] = 0;
    if (!full || full[0] != '/') return;

    UINTN last_slash = 0;
    for (UINTN i = 0; full[i]; i++)
        if (full[i] == '/') last_slash = i;

    if (dir && dir_cap) {
        UINTN k = 0;
        while (k <= last_slash && k + 1 < dir_cap) {
            dir[k] = full[k]; k++;
        }
        dir[k] = 0;
        /* path_push convention requires trailing '/'; root is "/" alone. */
        if (k > 1 && dir[k - 1] != '/' && k + 1 < dir_cap) {
            dir[k++] = '/'; dir[k] = 0;
        }
        if (k == 0) { dir[0] = '/'; dir[1] = 0; }
    }
    if (base && base_cap) {
        UINTN m = 0;
        UINTN i = last_slash + 1;
        while (full[i] && m + 1 < base_cap) base[m++] = full[i++];
        base[m] = 0;
    }
}

static BOOLEAN str_eq(const char *a, const char *b)
{
    while (*a && *b) { if (*a != *b) return FALSE; a++; b++; }
    return *a == 0 && *b == 0;
}

static void select_file_by_name(const char *basename)
{
    if (!basename || !basename[0]) return;
    for (UINT32 i = 0; i < picker.file_count; i++) {
        if (str_eq(picker.files[i].name, basename)) {
            picker.file_selected = i;
            /* clamp_files_scroll re-evaluates scroll on next draw — but
             * selection alone doesn't trigger a clamp here.  The next
             * focus change / draw will reconcile. */
            return;
        }
    }
}

static void mount_selected_volume(void)
{
    picker_unmount();
    if (picker.vol_count == 0) return;

    /* Never mount a disk the guest holds raw — leave the browse empty. */
    fs_volume_info_t dinfo;
    if (!EFI_ERROR(fs_volume_get_visible(picker.vol_selected, NULL, &dinfo)) &&
        dinfo.disabled) {
        picker.vol_active  = picker.vol_selected;
        picker.cur_path[0] = '/';
        picker.cur_path[1] = 0;
        return;
    }

    UINTN real = visible_to_real(picker.vol_selected);
    if (real == (UINTN)-1) return;
    EFI_STATUS s = fs_volume_open(real, &picker.cur_vol);
    if (EFI_ERROR(s)) {
        picker.cur_vol = NULL;
        return;
    }
    picker.vol_active = picker.vol_selected;
    picker.cur_path[0] = '/';
    picker.cur_path[1] = 0;
    reload_entries();
}

static void clamp_files_scroll(void)
{
    if (picker.file_count == 0) { picker.file_scroll = 0; return; }
    if (picker.file_selected < picker.file_scroll)
        picker.file_scroll = picker.file_selected;
    else if (picker.file_selected >= picker.file_scroll + LIST_VISIBLE)
        picker.file_scroll = picker.file_selected - (LIST_VISIBLE - 1);
}

static void clamp_dirs_scroll(void)
{
    if (picker.dir_count == 0) { picker.dir_scroll = 0; return; }
    if (picker.dir_selected < picker.dir_scroll)
        picker.dir_scroll = picker.dir_selected;
    else if (picker.dir_selected >= picker.dir_scroll + LIST_VISIBLE)
        picker.dir_scroll = picker.dir_selected - (LIST_VISIBLE - 1);
}

static void clamp_dropdown_scroll(void)
{
    if (picker.vol_count == 0) { picker.vol_dropdown_scroll = 0; return; }
    if (picker.vol_dropdown_sel < picker.vol_dropdown_scroll)
        picker.vol_dropdown_scroll = picker.vol_dropdown_sel;
    else if (picker.vol_dropdown_sel >= picker.vol_dropdown_scroll + DROP_VISIBLE)
        picker.vol_dropdown_scroll = picker.vol_dropdown_sel - (DROP_VISIBLE - 1);
}

/* ================================================================== */
/* Volume row formatting                                               */
/* ================================================================== */

static const char *bus_label(host_disk_t *hd)
{
    if (!hd) return "??? ";
    switch (hd->type) {
    case HOST_DISK_ATA:  return "ATA ";
    case HOST_DISK_AHCI: return "AHCI";
    case HOST_DISK_NVME: return "NVMe";
    case HOST_DISK_USB:  return "USB ";
    case HOST_DISK_BLOCKDEV:
        /* Pivot: the kernel owns the controller, so the only bus axis we
         * model (and that matters when picking media) is removable-vs-fixed. */
        return hd->is_usb ? "USB " : "Disk";
    }
    return "??? ";
}

static const char *fs_short_name(fs_type_t t)
{
    switch (t) {
    case FS_TYPE_FAT:  return "FAT";
    case FS_TYPE_EXT:  return "ext4";
    case FS_TYPE_NTFS: return "NTFS";
    case FS_TYPE_META: return "folder";   /* the machine folder — format_volume_row prints it on its own */
    default:           return "?";
    }
}

/* Volume 한 행 = "<BUS> — <Model> [<Label>] <Size> (<FS>)".  Size 는
 * 파티션 용량이라 파티션 속성 (Label, FS) 와 같이 묶음.  파티션 번호는
 * 표시 안 함.  Label 은 항상 [] 안에 — 비어 있으면 빈 괄호 그대로. */
static void format_volume_row(UINT32 idx, char *out, UINTN cap)
{
    if (out && cap) out[0] = 0;
    fs_volume_info_t info;
    if (EFI_ERROR(fs_volume_get_visible(idx, NULL, &info))) {
        s_app(out, cap, "(error)");
        return;
    }
    host_disk_t *hd = host_disk_get(info.host_disk_idx);

    /* The machine folder is a host directory (DESIGN-INSTALL-LAYOUT.md) — no bus,
     * no disk model, not a partition of its own. */
    if (info.type == FS_TYPE_META && !hd && info.partition_idx == 1) {
        s_app(out, cap, "Disk Pool [shared disk images] ");   /* volume.c is_pool */
        s_app_size(out, cap, info.size_bytes);
        s_app(out, cap, " free");
        return;
    }
    if (info.type == FS_TYPE_META) {
        s_app(out, cap, "Machine Folder [");
        s_app(out, cap, info.label);
        s_app(out, cap, "] ");
        s_app_size(out, cap, info.size_bytes);
        return;
    }

    /* First, so a long model name cannot push it out of the column. */
    if (info.disabled) s_app(out, cap, "[GUEST DISK] ");

    /* BUS — bus_label() 이 4-cell padded 반환 ("USB ", "ATA ", "AHCI",
     * "NVMe") 이라 다른 볼륨끼리 컬럼 정렬 유지. */
    s_app(out, cap, !hd && info.bus[0] ? info.bus : bus_label(hd));
    s_app(out, cap, " — ");          /* em-dash → CP437 ─ (cell-spanning) */

    /* Model — trailing space 제거 후 22 cell 까지 truncate. */
    {
        char m[24]; UINTN ml = 0;
        while (info.disk_model[ml] && ml < 22) {
            m[ml] = info.disk_model[ml];
            ml++;
        }
        while (ml > 0 && m[ml - 1] == ' ') ml--;
        m[ml] = 0;
        s_app(out, cap, ml ? m : "(unknown)");
    }

    s_app(out, cap, " [");
    {
        char lbl[16]; UINTN ll = 0;
        while (info.label[ll] && ll < 12) {
            lbl[ll] = info.label[ll];
            ll++;
        }
        lbl[ll] = 0;
        s_app(out, cap, lbl);
    }
    s_app(out, cap, "] ");
    s_app_size(out, cap, info.size_bytes);
    s_app(out, cap, " (");
    s_app(out, cap, fs_short_name(info.type));
    s_app(out, cap, ")");

}

/* ================================================================== */
/* Lifecycle                                                           */
/* ================================================================== */

static void finish_with_cancel(void)
{
    picker_unmount();
    picker.result_pending  = TRUE;
    picker.result_cancelled = TRUE;
    picker.result_ejected  = FALSE;
    picker.result_volume_idx = 0;
    picker.result_path[0]  = 0;
    picker.active = FALSE;
}

static void finish_with_select(const char *fname)
{
    picker.result_pending = TRUE;
    picker.result_cancelled = FALSE;
    picker.result_ejected   = FALSE;
    /* Result carries the *real* fs_volume index — callers feed it back
     * into fs_volume_format_ref / fs_volume_open without seeing the
     * picker's hidden-skipping view. */
    picker.result_volume_idx = visible_to_real(picker.vol_active);

    picker.result_path[0] = 0;
    s_app(picker.result_path, sizeof(picker.result_path), picker.cur_path);
    s_app(picker.result_path, sizeof(picker.result_path), fname);

    /* Stay open: the caller validates the choice (drive-type fit etc.)
     * and either dismisses us via ui_picker_close() on accept, or leaves
     * us live so the user can pick a different file after the modal
     * dismisses.  Don't drop the volume mount either — re-use it for
     * subsequent picks. */
}

/* Slot-clear path: user pressed [Eject].  Result carries no volume/path —
 * caller dispatches by trigger to know which FDD/CD slot to empty.  Like
 * cancel, we unmount + drop active so a re-open starts fresh. */
static void finish_with_eject(void)
{
    picker_unmount();
    picker.result_pending  = TRUE;
    picker.result_cancelled = FALSE;
    picker.result_ejected  = TRUE;
    picker.result_volume_idx = 0;
    picker.result_path[0]  = 0;
    picker.active = FALSE;
}

static void (*g_del_cb)(const char *ref, const char *name, UINT64 size_bytes);
static void (*g_copy_cb)(const char *ref, const char *name, UINT64 size_bytes);
static void (*g_ren_cb)(const char *ref, const char *name, UINT64 size_bytes);

void ui_picker_set_delete_cb(void (*cb)(const char *ref, const char *name, UINT64 size_bytes))
{
    g_del_cb = cb;
}

void ui_picker_set_copy_cb(void (*cb)(const char *ref, const char *name, UINT64 size_bytes))
{
    g_copy_cb = cb;
}

void ui_picker_set_rename_cb(void (*cb)(const char *ref, const char *name, UINT64 size_bytes))
{
    g_ren_cb = cb;
}

void ui_picker_open_save(const char *title, ui_picker_filter_t filter, UINT16 trigger,
                         const char *initial_ref)
{
    ui_picker_open(title, filter, trigger, initial_ref);
    picker.save_mode = TRUE;
    picker.has_media = FALSE;                     /* no Eject: nothing is chosen yet */
}

/* §copy-disk — file actions are keys only (Norton Commander's F5 / F6 / F8, Del too); they
 * are listed by F1 / «F1 Help» (2026-11-19 user: buttons on the Files border looked cluttered). */

/* «F1 Help» on the box's bottom border, right side (2026-11-19 user: the file actions are
 * mostly keys, so the keys need a place to be read). */
#define HELP_TAG_TEXT " F1 Help "
#define HELP_TAG_W    9
#define HELP_TAG_ROW  (PICKER_BOX_CY + PICKER_BOX_H - 1)
#define HELP_TAG_COL  (PICKER_BOX_CX + PICKER_BOX_W - 3 - HELP_TAG_W)

static void show_help(void)
{
    static const char *lines[16];
    UINT32 n = 0;
    lines[n++] = "";
    lines[n++] = "  Up / Down     Move between the rows";
    lines[n++] = "  Left / Right  Files <-> Directories, options";
    lines[n++] = "  Enter         Pick the file / open the folder";
    lines[n++] = "  Backspace     Up one folder";
    lines[n++] = "  Esc           Close without picking";
    if (g_copy_cb || g_ren_cb || g_del_cb) {
        lines[n++] = "";
        lines[n++] = "  On the selected file:";
        if (g_copy_cb) lines[n++] = "  F5            Copy it";
        if (g_ren_cb)  lines[n++] = "  F6            Rename it";
        if (g_del_cb)  lines[n++] = "  F8 / Del      Delete it";
    }
    lines[n++] = "";
    ui_modal_info_lines("Picker Keys", lines, n, UI_MODAL_LINES_LEFT);
}

/* Hand the selected file's volume ref to a file-action callback. */
static void file_action(void (*cb)(const char *ref, const char *name, UINT64 size_bytes))
{
    if (!cb || !picker.file_count) return;
    static char ref[512], path[512];
    const fs_dirent_t *e = &picker.files[picker.file_selected];
    path[0] = 0;
    s_app(path, sizeof path, picker.cur_path);
    s_app(path, sizeof path, e->name);
    if (!EFI_ERROR(fs_volume_format_ref(visible_to_real(picker.vol_active), path, ref, sizeof ref)))
        cb(ref, e->name, e->size_bytes);
}

void ui_picker_refresh(void)
{
    if (!picker.active) return;
    UINT32 keep = picker.file_selected;
    reload_entries();
    if (picker.file_count) picker.file_selected = keep < picker.file_count ? keep : picker.file_count - 1;
}

void ui_picker_open(const char *title,
                    ui_picker_filter_t filter,
                    UINT16 trigger,
                    const char *initial_ref)
{
    g_del_cb                = NULL;
    g_copy_cb               = NULL;
    g_ren_cb                = NULL;
    picker.save_mode        = FALSE;
    picker.active           = TRUE;
    picker.filter           = (UINT8)filter;
    build_valid_filters((UINT8)filter);
    g_rom_ctx = filter == PICKER_FILTER_ROM;
    g_img_ctx = filter == PICKER_FILTER_IMAGE;
    g_edid_ctx = filter == PICKER_FILTER_EDID;
    picker.filter_highlight = filter_idx_of((UINT8)filter);
    picker.trigger          = trigger;
    /* 초기 focus = VOLUME — 다이얼로그 최상단에서 시작.  ISO/IMG 필터가
     * 적용된 상태에서 root 에 매칭 파일이 없으면 FILES 가 (no files) 라
     * sel 대상이 없는데 거기서 시작하면 "선택 사라진" 듯한 인상.  Volume
     * 부터 자연스럽게 ↓ 로 진행. */
    picker.focus            = FOCUS_VOLUME;
    picker.last_list_panel  = FOCUS_FILES;
    picker.path_highlight   = 0;
    str_copy(picker.title, sizeof(picker.title), title ? title : "Select File");

    picker.vol_count    = (UINT32)fs_volume_visible_count();
    picker.vol_selected = 0;
    picker.vol_active   = (UINT32)-1;
    picker.cur_vol      = NULL;
    picker.cur_path[0]  = '/';
    picker.cur_path[1]  = 0;

    picker.vol_dropdown_open   = FALSE;
    picker.vol_dropdown_sel    = 0;
    picker.vol_dropdown_scroll = 0;

    /* initial_ref non-empty = caller's slot currently has media → expose
     * [Eject] button.  Empty / NULL = no media → button hidden. */
    /* A ref that ends in '/' only says WHERE to start (e.g. a hard disk with no
     * image yet opening on the disk pool, pool:/) — nothing loaded to eject. */
    {
        UINTN rl = 0;
        while (initial_ref && initial_ref[rl]) rl++;
        picker.has_media = (rl && initial_ref[rl - 1] != '/') ? TRUE : FALSE;
    }

    picker.result_pending   = FALSE;
    picker.result_cancelled = FALSE;
    picker.result_ejected   = FALSE;
    picker.result_volume_idx = 0;
    picker.result_path[0]   = 0;

    /* Resolve `initial_ref` (if any) into preset volume + dir + basename.
     * Failures (volume gone / hidden) silently fall back to the first
     * visible volume's root — that matches what the user would see if
     * they opened the picker fresh, which is the least surprising. */
    char preset_dir[FS_NAME_MAX]      = { 0 };
    char preset_basename[FS_NAME_MAX] = { 0 };
    UINT32 preset_vis = (UINT32)-1;
    if (initial_ref && initial_ref[0]) {
        char buf[FS_NAME_MAX];
        UINTN i = 0;
        while (initial_ref[i] && i + 1 < sizeof(buf)) { buf[i] = initial_ref[i]; i++; }
        buf[i] = 0;

        UINTN real_idx = 0;
        const char *path_in_buf = NULL;
        if (fs_volume_resolve_ref(buf, &real_idx, &path_in_buf) == EFI_SUCCESS
            && path_in_buf) {
            UINT32 vis = real_to_visible(real_idx);
            if (vis != (UINT32)-1) {
                preset_vis = vis;
                split_dir_basename(path_in_buf,
                                   preset_dir, sizeof(preset_dir),
                                   preset_basename, sizeof(preset_basename));
            }
        }
    }

    if (preset_vis != (UINT32)-1) picker.vol_selected = preset_vis;

    /* Never start on a volume the guest holds raw — the first one the host may open. */
    {
        fs_volume_info_t vi;
        if (!EFI_ERROR(fs_volume_get_visible(picker.vol_selected, NULL, &vi)) && vi.disabled)
            for (UINT32 v = 0; v < picker.vol_count; v++)
                if (!EFI_ERROR(fs_volume_get_visible(v, NULL, &vi)) && !vi.disabled) {
                    picker.vol_selected = v; break;
                }
    }

    mount_selected_volume();   /* mounts at root */

    /* Jump to preset directory if it still exists.  Use a transient
     * fs_dir_open as a probe — reload_entries below would silently
     * leave an empty list on a missing path, which would look like a
     * truly-empty volume to the user. */
    if (picker.cur_vol &&
        preset_dir[0] &&
        !(preset_dir[0] == '/' && preset_dir[1] == 0)) {
        fs_dir_t *d = NULL;
        if (fs_dir_open(picker.cur_vol, preset_dir, &d) == EFI_SUCCESS) {
            fs_dir_close(d);
            str_copy(picker.cur_path, sizeof(picker.cur_path), preset_dir);
            reload_entries();
        }
        /* else: directory gone — keep cur_path at root, drop basename
         * preset (basename match below would never succeed in the wrong
         * directory anyway). */
    }

    if (preset_basename[0]) {
        select_file_by_name(preset_basename);
        clamp_files_scroll();
    }
}

void ui_picker_has_media(void) { picker.has_media = TRUE; }
void ui_picker_set_has_media(BOOLEAN on) { picker.has_media = on; }

BOOLEAN ui_picker_is_active(void)
{
    return picker.active;
}

void ui_picker_dismiss(void)
{
    if (!picker.active) return;
    finish_with_cancel();
}

void ui_picker_close(void)
{
    if (!picker.active) return;
    picker_unmount();
    picker.active = FALSE;
}

/* ================================================================== */
/* Action helpers                                                      */
/* ================================================================== */

static void activate_dir_entry(UINT32 idx)
{
    if (idx >= picker.dir_count) return;
    const fs_dirent_t *e = &picker.dirs[idx];
    if (e->name[0] == '.' && e->name[1] == '.' && e->name[2] == 0) {
        path_pop(picker.cur_path);
    } else {
        path_push(picker.cur_path, sizeof(picker.cur_path), e->name);
    }
    reload_entries();
}

static void activate_ok(void)
{
    if (picker.save_mode) { finish_with_select(""); return; }   /* this folder */
    if (picker.file_count == 0 || picker.file_selected >= picker.file_count)
        return;
    finish_with_select(picker.files[picker.file_selected].name);
}

static void apply_filter_highlight(void)
{
    UINT8 new_filter = picker.valid_filters[picker.filter_highlight];
    if (picker.filter == new_filter) return;
    picker.filter = new_filter;
    reload_entries();
}

static void jump_to_segment(UINT32 keep)
{
    path_truncate_to(picker.cur_path, sizeof(picker.cur_path), keep);
    reload_entries();
}

static void open_dropdown(void)
{
    if (picker.vol_count == 0) return;
    picker.vol_dropdown_open   = TRUE;
    picker.vol_dropdown_sel    = picker.vol_selected;
    picker.vol_dropdown_scroll = 0;
    clamp_dropdown_scroll();
}

static void apply_dropdown(void)
{
    /* 사용자가 픽한 인덱스로 mount 새로 — vol_selected 와 vol_active 갱신. */
    picker.vol_dropdown_open = FALSE;
    if (picker.vol_dropdown_sel == picker.vol_selected) return;

    /* A disk handed to the guest raw can't be browsed host-side — refuse the
     * switch (keep the current volume) and say why. */
    fs_volume_info_t info;
    if (!EFI_ERROR(fs_volume_get_visible(picker.vol_dropdown_sel, NULL, &info)) &&
        info.disabled) {
        static const char *const msg[] = {
            "This disk is the guest's (raw passthrough).",
            "The host cannot open it while the guest",
            "has it.",
        };
        ui_modal_info_lines("Disk In Use", msg, 3, UI_MODAL_LINES_LEFT);
        return;
    }
    picker.vol_selected = picker.vol_dropdown_sel;
    mount_selected_volume();
}

/* ================================================================== */
/* Stop transitions                                                    */
/* ================================================================== */

/* LIST 위로 — PATH stop 이 의미 있을 때 (segs > 1) 거기로, 아니면
 * VOLUME 으로.  ↑ from FILES/DIRS, ↑/← from FILTER 가 leak 시 사용. */
static void go_above_list(void)
{
    if (path_segment_count(picker.cur_path) > 1) {
        picker.focus = FOCUS_PATH;
    } else {
        picker.focus = FOCUS_VOLUME;
    }
}

/* LIST 진입 — last_list_panel 우선 (회색 echo 가 있는 패널), 비었으면
 * 반대 패널, 둘 다 비면 leak_target 으로 leak.  sel 보존.
 *
 *   VOLUME ↓ / →   : leak_target = FILTER  (아래로 빠짐)
 *   FILTER ↑       : leak_target = VOLUME  (위로 빠짐)
 *   FILTER 첫 라디오 ← : leak_target = VOLUME  (좌상으로 빠짐)
 */
static void enter_list_or_leak(UINT8 leak_target)
{
    UINT8 first = picker.last_list_panel;
    UINT8 other = (first == FOCUS_FILES) ? FOCUS_DIRS : FOCUS_FILES;
    UINT32 first_count = (first == FOCUS_FILES)
                            ? picker.file_count : picker.dir_count;
    UINT32 other_count = (other == FOCUS_FILES)
                            ? picker.file_count : picker.dir_count;
    if (first_count > 0) {
        picker.focus = first;
        picker.last_list_panel = first;
        if (first == FOCUS_FILES) clamp_files_scroll();
        else                       clamp_dirs_scroll();
    } else if (other_count > 0) {
        picker.focus = other;
        picker.last_list_panel = other;
        if (other == FOCUS_FILES) clamp_files_scroll();
        else                       clamp_dirs_scroll();
    } else {
        /* 위쪽 leak 은 PATH 가 의미 있을 때 거기로 한 단계 더 가도록. */
        if (leak_target == FOCUS_VOLUME) {
            go_above_list();
        } else {
            picker.focus = leak_target;
        }
    }
}

/* ================================================================== */
/* Input routing                                                       */
/* ================================================================== */

void ui_picker_handle_key(UINT16 key, BOOLEAN down)
{
    if (!picker.active || !down) return;

    /* Volume 드롭다운 OPEN — sub-mode.  ↑↓ 만 픽, Enter/Esc 닫음. */
    if (picker.vol_dropdown_open) {
        if (KBD_KEY_IS_E0(key)) {
            UINT8 sc = (UINT8)(key & 0xFF);
            if (sc == 0x48 /* Up */) {
                if (picker.vol_dropdown_sel > 0) {
                    picker.vol_dropdown_sel--;
                    clamp_dropdown_scroll();
                }
            } else if (sc == 0x50 /* Down */) {
                if (picker.vol_dropdown_sel + 1 < picker.vol_count) {
                    picker.vol_dropdown_sel++;
                    clamp_dropdown_scroll();
                }
            }
            return;
        }
        UINT8 sc = (UINT8)(key & 0xFF);
        if (sc == 0x01 /* Esc */) {
            picker.vol_dropdown_open = FALSE;
        } else if (sc == 0x1C /* Enter */) {
            apply_dropdown();
        }
        return;
    }

    /* 닫힌 상태 — 일반 stop 네비게이션. */
    if (KBD_KEY_IS_E0(key)) {
        UINT8 sc = (UINT8)(key & 0xFF);
        switch (sc) {
        case 0x53: /* Delete — §del-disk: the caller says whether, and asks */
            file_action(g_del_cb);           /* any focus — as F8 */
            return;
        case 0x48: /* Up */
            switch (picker.focus) {
            case FOCUS_VOLUME: /* prev stop 없음 */ break;
            case FOCUS_PATH:
                picker.focus = FOCUS_VOLUME;
                break;
            case FOCUS_FILES:
                if (picker.file_selected > 0) {
                    picker.file_selected--;
                    clamp_files_scroll();
                } else go_above_list();
                break;
            case FOCUS_DIRS:
                if (picker.dir_selected > 0) {
                    picker.dir_selected--;
                    clamp_dirs_scroll();
                } else go_above_list();
                break;
            case FOCUS_FILTER:
                enter_list_or_leak(FOCUS_VOLUME);
                break;
            case FOCUS_EJECT:
            case FOCUS_OK:
            case FOCUS_CANCEL:
                picker.focus = FOCUS_FILTER;
                break;
            }
            break;

        case 0x50: /* Down */
            switch (picker.focus) {
            case FOCUS_VOLUME:
                /* PATH 가 의미 있으면 (segs > 1) 거기서 한 번 멈춤. */
                if (path_segment_count(picker.cur_path) > 1) {
                    picker.focus = FOCUS_PATH;
                } else {
                    enter_list_or_leak(FOCUS_FILTER);
                }
                break;
            case FOCUS_PATH:
                enter_list_or_leak(FOCUS_FILTER);
                break;
            case FOCUS_FILES:
                if (picker.file_selected + 1 < picker.file_count) {
                    picker.file_selected++;
                    clamp_files_scroll();
                } else picker.focus = FOCUS_FILTER;
                break;
            case FOCUS_DIRS:
                if (picker.dir_selected + 1 < picker.dir_count) {
                    picker.dir_selected++;
                    clamp_dirs_scroll();
                } else picker.focus = FOCUS_FILTER;
                break;
            case FOCUS_FILTER:
                /* OK 는 항상 leftmost button — has_media 무관, 의도치 않은
                 * eject 방지를 위해 default focus 는 안전한 OK 로. */
                picker.focus = FOCUS_OK;
                break;
            case FOCUS_EJECT:
            case FOCUS_OK:
            case FOCUS_CANCEL:
                /* next stop 없음 */
                break;
            }
            break;

        case 0x4B: /* Left */
            switch (picker.focus) {
            case FOCUS_VOLUME: /* lateral / prev 없음 */ break;
            case FOCUS_PATH:
                if (picker.path_highlight > 0) {
                    picker.path_highlight--;
                } else {
                    /* 첫 segment ([/]) 의 ← → VOLUME */
                    picker.focus = FOCUS_VOLUME;
                }
                break;
            case FOCUS_FILES:
                /* leftmost panel → leak to VOLUME (또는 PATH 가 있으면 PATH) */
                go_above_list();
                break;
            case FOCUS_DIRS:
                /* lateral: → FILES (보존된 file_selected).  비었으면
                 * ← 방향 그대로 VOLUME(또는 PATH) 으로 leak. */
                if (picker.file_count > 0) {
                    picker.focus = FOCUS_FILES;
                    picker.last_list_panel = FOCUS_FILES;
                    clamp_files_scroll();
                } else {
                    go_above_list();
                }
                break;
            case FOCUS_FILTER:
                if (picker.filter_highlight > 0) {
                    picker.filter_highlight--;
                } else {
                    /* 첫 라디오의 ← → leak to LIST. */
                    enter_list_or_leak(FOCUS_VOLUME);
                }
                break;
            case FOCUS_OK:
                /* OK 는 항상 leftmost button — ← 로 FILTER 로 leak. */
                picker.focus = FOCUS_FILTER;
                break;
            case FOCUS_EJECT:
                picker.focus = FOCUS_OK;
                break;
            case FOCUS_CANCEL:
                /* with media: EJECT 가 OK 와 Cancel 사이.  없으면 직접 OK. */
                picker.focus = picker.has_media ? FOCUS_EJECT : FOCUS_OK;
                break;
            }
            break;

        case 0x4D: /* Right */
            switch (picker.focus) {
            case FOCUS_VOLUME:
                /* lateral 없음 → ↓ 와 동일 (PATH 우선) */
                if (path_segment_count(picker.cur_path) > 1) {
                    picker.focus = FOCUS_PATH;
                } else {
                    enter_list_or_leak(FOCUS_FILTER);
                }
                break;
            case FOCUS_PATH: {
                UINT32 segs = path_segment_count(picker.cur_path);
                if ((UINT32)picker.path_highlight + 1 < segs) {
                    picker.path_highlight++;
                } else {
                    /* 마지막 segment 의 → → LIST */
                    enter_list_or_leak(FOCUS_FILTER);
                }
                break;
            }
            case FOCUS_FILES:
                /* lateral: → DIRS (보존된 dir_selected).  비었으면
                 * → 방향 그대로 FILTER 첫 라디오로 leak. */
                if (picker.dir_count > 0) {
                    picker.focus = FOCUS_DIRS;
                    picker.last_list_panel = FOCUS_DIRS;
                    clamp_dirs_scroll();
                } else {
                    picker.focus = FOCUS_FILTER;
                    picker.filter_highlight = 0;
                }
                break;
            case FOCUS_DIRS:
                /* rightmost panel → leak to FILTER first radio (사용자
                 * 명시 — 긴 list 순회 부담 덜기). */
                picker.focus = FOCUS_FILTER;
                picker.filter_highlight = 0;
                break;
            case FOCUS_FILTER:
                if (picker.filter_highlight + 1 < picker.valid_count) {
                    picker.filter_highlight++;
                } else {
                    /* 마지막 filter 의 → → button row leftmost = OK. */
                    picker.focus = FOCUS_OK;
                }
                break;
            case FOCUS_OK:
                /* with media: EJECT 가 다음.  없으면 바로 CANCEL. */
                picker.focus = picker.has_media ? FOCUS_EJECT : FOCUS_CANCEL;
                break;
            case FOCUS_EJECT:
                picker.focus = FOCUS_CANCEL;
                break;
            case FOCUS_CANCEL:
                /* next 없음 */
                break;
            }
            break;
        }
        return;
    }

    UINT8 sc = (UINT8)(key & 0xFF);
    if (sc == 0x01 /* Esc */) {
        finish_with_cancel();
        return;
    }
    if (sc == 0x3F /* F5 */ || sc == 0x40 /* F6 */ || sc == 0x42 /* F8 */) {   /* §copy-disk */
        file_action(sc == 0x3F ? g_copy_cb : sc == 0x40 ? g_ren_cb : g_del_cb);   /* any focus */
        return;
    }
    if (sc == 0x3B /* F1 */) {
        show_help();
        return;
    }
    if (sc == 0x1C /* Enter */) {
        switch (picker.focus) {
        case FOCUS_VOLUME:
            open_dropdown();
            break;
        case FOCUS_PATH:
            jump_to_segment(picker.path_highlight);
            /* path 변경 후 list 로 자동 이동 — 사용자가 새 위치 즉시
             * 탐색 가능하게.  새 위치에서 list 가 비면 enter_list_or_leak
             * 가 FILTER 로 보냄. */
            enter_list_or_leak(FOCUS_FILTER);
            break;
        case FOCUS_FILES:
            activate_ok();
            break;
        case FOCUS_DIRS:
            activate_dir_entry(picker.dir_selected);
            break;
        case FOCUS_FILTER:
            apply_filter_highlight();
            break;
        case FOCUS_EJECT:
            finish_with_eject();
            break;
        case FOCUS_OK:
            activate_ok();
            break;
        case FOCUS_CANCEL:
            finish_with_cancel();
            break;
        }
        return;
    }
    if (sc == 0x0E /* Backspace */) {
        if (!path_at_root(picker.cur_path)) {
            path_pop(picker.cur_path);
            reload_entries();
        }
        return;
    }
    /* Tab/Space 의도적 no-op — Setup 컨벤션 따라 ↑↓/Enter 가 primary. */
}

BOOLEAN ui_picker_handle_escape(void)
{
    if (!picker.active) return FALSE;
    if (picker.vol_dropdown_open) {
        picker.vol_dropdown_open = FALSE;
        return TRUE;
    }
    finish_with_cancel();
    return TRUE;
}

/* 드롭다운 popup geometry — draw + hit-test 공유. */
static void dropdown_geometry(UINT32 *out_x, UINT32 *out_y,
                              UINT32 *out_w, UINT32 *out_h,
                              UINT32 *out_visible)
{
    UINT32 x = VOL_BRACKET_L;
    UINT32 w = VOL_BRACKET_R - VOL_BRACKET_L + 1;
    UINT32 visible = picker.vol_count > DROP_VISIBLE
                       ? DROP_VISIBLE : picker.vol_count;
    UINT32 h = visible + 2;
    UINT32 y = VOL_ROW + 1;
    if (out_x) *out_x = x;
    if (out_y) *out_y = y;
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    if (out_visible) *out_visible = visible;
}

/* Compute centred button column positions for the current row layout.
 * has_media = TRUE  → 3 buttons: [OK] [Eject Current Image] [Cancel]
 * has_media = FALSE → 2 buttons: [OK]                       [Cancel]
 * `out_eject_col` is set to NO_EJECT_COL when no eject button is shown.
 * OK stays in the leftmost commit position regardless of has_media — Down ↓
 * from the FILTER row always lands on OK, so an accidental Enter cannot
 * eject by mistake.  Shared by render + hit-test so geometry can't drift
 * between them. */
#define NO_EJECT_COL ((UINT32)-1)
static void button_cols(UINT32 *out_eject_col,
                        UINT32 *out_ok_col,
                        UINT32 *out_cancel_col)
{
    UINT32 total;
    if (picker.has_media) {
        total = BTN_OK_W + BTN_GAP + BTN_EJECT_W + BTN_GAP + BTN_CANCEL_W;
        UINT32 ok_col = PICKER_BOX_CX + (PICKER_BOX_W - total) / 2;
        *out_ok_col     = ok_col;
        *out_eject_col  = ok_col + BTN_OK_W + BTN_GAP;
        *out_cancel_col = *out_eject_col + BTN_EJECT_W + BTN_GAP;
    } else {
        total = BTN_OK_W + BTN_GAP + BTN_CANCEL_W;
        *out_eject_col  = NO_EJECT_COL;
        *out_ok_col     = PICKER_BOX_CX + (PICKER_BOX_W - total) / 2;
        *out_cancel_col = *out_ok_col + BTN_OK_W + BTN_GAP;
    }
}

void ui_picker_handle_hover(INT32 px, INT32 py)
{
    if (!picker.active) return;
    if (px < 0 || py < 0) return;
    UINT32 col = (UINT32)px / UI_CELL_W;
    UINT32 row = (UINT32)py / UI_CELL_H;

    /* Dropdown open — hover on dropdown options only. */
    if (picker.vol_dropdown_open) {
        UINT32 dx, dy, dw, dh, vis;
        dropdown_geometry(&dx, &dy, &dw, &dh, &vis);
        if (row >= dy + 1 && row < dy + 1 + vis
            && col >= dx + 1 && col < dx + dw - 1) {
            UINT32 idx = picker.vol_dropdown_scroll + (row - dy - 1);
            if (idx < picker.vol_count) {
                picker.vol_dropdown_sel = idx;
            }
        }
        return;
    }

    /* Breadcrumb hover — focus 만 옮김 + 그 segment 로 highlight 이동. */
    if (row == PATH_ROW) {
        for (UINT8 i = 0; i < picker.bc_count; i++) {
            if (col >= picker.bc[i].col_start && col < picker.bc[i].col_end) {
                picker.focus = FOCUS_PATH;
                picker.path_highlight = (UINT8)i;
                return;
            }
        }
    }

    /* Files panel hover. */
    if (row >= LIST_FIRST_ROW && row < LIST_FIRST_ROW + LIST_VISIBLE
        && col >= FILES_INNER && col < FILES_INNER + FILES_INNER_W) {
        UINT32 idx = picker.file_scroll + (row - LIST_FIRST_ROW);
        if (idx < picker.file_count) {
            picker.file_selected = idx;
            picker.focus = FOCUS_FILES;
            picker.last_list_panel = FOCUS_FILES;
        }
        return;
    }
    /* Dirs panel hover. */
    if (row >= LIST_FIRST_ROW && row < LIST_FIRST_ROW + LIST_VISIBLE
        && col >= DIRS_INNER && col < DIRS_INNER + DIRS_INNER_W) {
        UINT32 idx = picker.dir_scroll + (row - LIST_FIRST_ROW);
        if (idx < picker.dir_count) {
            picker.dir_selected = idx;
            picker.focus = FOCUS_DIRS;
            picker.last_list_panel = FOCUS_DIRS;
        }
        return;
    }
}

BOOLEAN ui_picker_handle_click(INT32 px, INT32 py, UINT8 button)
{
    if (!picker.active) return TRUE;

    if (button == 1) {
        if (picker.vol_dropdown_open)
            picker.vol_dropdown_open = FALSE;
        else
            finish_with_cancel();
        return TRUE;
    }
    if (button != 0) return TRUE;
    if (px < 0 || py < 0) return TRUE;

    UINT32 col = (UINT32)px / UI_CELL_W;
    UINT32 row = (UINT32)py / UI_CELL_H;

    /* Dropdown open — option click 처리, 외부 클릭은 swallow. */
    if (picker.vol_dropdown_open) {
        UINT32 dx, dy, dw, dh, vis;
        dropdown_geometry(&dx, &dy, &dw, &dh, &vis);
        if (row >= dy + 1 && row < dy + 1 + vis
            && col >= dx + 1 && col < dx + dw - 1) {
            UINT32 idx = picker.vol_dropdown_scroll + (row - dy - 1);
            if (idx < picker.vol_count) {
                picker.vol_dropdown_sel = idx;
                apply_dropdown();
            }
        }
        return TRUE;
    }

    /* Volume bracket — 클릭 = 드롭다운 오픈 (mouse 는 직접 액션). */
    if (row == VOL_ROW && col >= VOL_BRACKET_L && col <= VOL_BRACKET_R) {
        picker.focus = FOCUS_VOLUME;
        open_dropdown();
        return TRUE;
    }

    /* Breadcrumb 클릭 — focus=PATH + 클릭한 segment 로 점프, 그 후 list 로
     * 자동 이동 (키보드 Enter 와 동일 정책). */
    if (row == PATH_ROW) {
        for (UINT8 i = 0; i < picker.bc_count; i++) {
            if (col >= picker.bc[i].col_start && col < picker.bc[i].col_end) {
                picker.focus = FOCUS_PATH;
                picker.path_highlight = (UINT8)i;
                jump_to_segment(picker.bc[i].segments_to_keep);
                enter_list_or_leak(FOCUS_FILTER);
                return TRUE;
            }
        }
    }

    if (row == HELP_TAG_ROW && col >= HELP_TAG_COL && col < HELP_TAG_COL + HELP_TAG_W) {
        show_help();
        return TRUE;
    }

    /* Files panel click — focus + select.  확정은 Enter / OK. */
    if (row >= LIST_FIRST_ROW && row < LIST_FIRST_ROW + LIST_VISIBLE
        && col >= FILES_INNER && col < FILES_INNER + FILES_INNER_W) {
        UINT32 idx = picker.file_scroll + (row - LIST_FIRST_ROW);
        if (idx < picker.file_count) {
            picker.file_selected = idx;
            picker.focus = FOCUS_FILES;
            picker.last_list_panel = FOCUS_FILES;
        }
        return TRUE;
    }

    /* Dirs panel click — 즉시 descend (디렉토리는 단말이 아님). */
    if (row >= LIST_FIRST_ROW && row < LIST_FIRST_ROW + LIST_VISIBLE
        && col >= DIRS_INNER && col < DIRS_INNER + DIRS_INNER_W) {
        UINT32 idx = picker.dir_scroll + (row - LIST_FIRST_ROW);
        if (idx < picker.dir_count) {
            picker.dir_selected = idx;
            picker.focus = FOCUS_DIRS;
            picker.last_list_panel = FOCUS_DIRS;
            activate_dir_entry(idx);
        }
        return TRUE;
    }

    /* Filter radio — 마우스 클릭은 직접 적용 (highlight + value 동시).
     * 컨텍스트별 valid 한 라디오만 hit-test. */
    if (row == FLT_ROW) {
        for (UINT8 i = 0; i < picker.valid_count; i++) {
            UINT32 opt_col = FLT_FIRST_COL + i * FLT_OPT_W;
            if (col >= opt_col && col < opt_col + FLT_OPT_W) {
                picker.focus = FOCUS_FILTER;
                picker.filter_highlight = i;
                apply_filter_highlight();
                return TRUE;
            }
        }
    }

    /* Buttons. */
    if (row == BTN_ROW) {
        UINT32 eject_col, ok_col, cancel_col;
        button_cols(&eject_col, &ok_col, &cancel_col);
        if (eject_col != NO_EJECT_COL &&
            col >= eject_col && col < eject_col + BTN_EJECT_W) {
            picker.focus = FOCUS_EJECT;
            finish_with_eject();
            return TRUE;
        }
        if (col >= ok_col && col < ok_col + BTN_OK_W) {
            picker.focus = FOCUS_OK;
            activate_ok();
            return TRUE;
        }
        if (col >= cancel_col && col < cancel_col + BTN_CANCEL_W) {
            picker.focus = FOCUS_CANCEL;
            finish_with_cancel();
            return TRUE;
        }
    }

    return TRUE;
}

/* ================================================================== */
/* Result                                                              */
/* ================================================================== */

BOOLEAN ui_picker_consume_result(ui_picker_result_t *out)
{
    if (!picker.result_pending) return FALSE;
    if (out) {
        out->cancelled  = picker.result_cancelled;
        out->ejected    = picker.result_ejected;
        out->trigger    = picker.trigger;
        out->volume_idx = picker.result_volume_idx;
        str_copy(out->path, sizeof(out->path), picker.result_path);
    }
    picker.result_pending = FALSE;
    return TRUE;
}

/* ================================================================== */
/* Render                                                              */
/* ================================================================== */

/* src cut to max_cells screen cells (UTF-8 aware — never splits a character;
 * full-width ones count two), ending in '·' when something was cut. */
static void truncate_value(char *dst, UINTN dst_cap,
                           const char *src, UINT32 max_cells)
{
    if (!dst || dst_cap == 0) return;
    UINTN n;
    if (ui_strwidth_cells(src) <= max_cells) n = s_len(src);
    else n = ui_utf8_fit(src, max_cells ? max_cells - 1 : 0, NULL);
    while (n > 0 && n + 3 > dst_cap) {             /* buffer bound — back to a character start */
        n--;
        while (n > 0 && ((UINT8)src[n] & 0xC0) == 0x80) n--;
    }
    UINTN i = 0;
    for (; i < n; i++) dst[i] = src[i];
    if (n < s_len(src) && i + 2 < dst_cap) { dst[i++] = (char)0xC2; dst[i++] = (char)0xB7; }   /* U+00B7 · */
    dst[i] = 0;
}

static UINT32 draw_breadcrumb_seg(surface_t *s, UINT32 col,
                                  const char *name, UINT32 name_len,
                                  UINT32 budget, UINT32 segments_to_keep,
                                  BOOLEAN highlighted)
{
    if (budget < 3) return 0;
    char seg[256];
    UINT32 nb = name_len < sizeof seg - 1 ? name_len : (UINT32)sizeof seg - 1;
    for (UINT32 i = 0; i < nb; i++) seg[i] = name[i];
    seg[nb] = 0;
    UINT32 max_inner = budget - 2;
    UINT32 name_cells = ui_strwidth_cells(seg);
    BOOLEAN truncated = (name_cells > max_inner);
    UINT32 inner;                                    /* cells of the name shown */
    UINTN  keep = ui_utf8_fit(seg, truncated ? (max_inner ? max_inner - 1 : 0) : max_inner, &inner);
    seg[keep] = 0;

    UINT32 col_start = col;
    UINT32 width = 2 + inner + (truncated ? 1 : 0);  /* [ + name + ] */

    UINT32 fg_text   = highlighted ? CGA_BLACK : CGA_LIGHT_CYAN;
    UINT32 fg_brkt   = highlighted ? CGA_BLACK : CGA_WHITE;
    UINT32 bg        = highlighted ? CGA_LIGHT_CYAN : CGA_BLUE;

    if (highlighted) {
        ui_fill_rect(s, col * UI_CELL_W, PATH_ROW * UI_CELL_H,
                     width * UI_CELL_W, UI_CELL_H, bg);
    }

    ui_draw_char(s, col * UI_CELL_W, PATH_ROW * UI_CELL_H,
                 '[', fg_brkt, bg);
    UINT32 c = col + 1;
    ui_draw_string(s, c, PATH_ROW, seg, fg_text, bg);
    c += inner;
    if (truncated) {
        ui_draw_char(s, c * UI_CELL_W, PATH_ROW * UI_CELL_H,
                     0xFA, fg_text, bg);
        c++;
    }
    ui_draw_char(s, c * UI_CELL_W, PATH_ROW * UI_CELL_H,
                 ']', fg_brkt, bg);
    UINT32 col_end = c + 1;

    if (picker.bc_count < PICKER_MAX_BC_SEGS) {
        picker.bc[picker.bc_count].col_start = (UINT8)col_start;
        picker.bc[picker.bc_count].col_end   = (UINT8)col_end;
        picker.bc[picker.bc_count].segments_to_keep = (UINT8)segments_to_keep;
        picker.bc_count++;
    }
    return col_end - col;
}

static void draw_path_row(surface_t *s)
{
    BOOLEAN is_focus = (picker.focus == FOCUS_PATH);
    UINT32 lab_fg = is_focus ? CGA_YELLOW : CGA_WHITE;
    ui_draw_string(s, PATH_LABEL_COL, PATH_ROW, "Path:", lab_fg, CGA_BLUE);
    picker.bc_count = 0;

    UINT32 col = PATH_VALUE_COL;
    UINT32 budget = PATH_VALUE_W;

    if (budget >= 2) {
        ui_draw_string(s, col, PATH_ROW, "> ", CGA_DARK_GRAY, CGA_BLUE);
        col += 2; budget -= 2;
    }
    {
        BOOLEAN h = is_focus && (picker.path_highlight == 0);
        UINT32 used = draw_breadcrumb_seg(s, col, "/", 1, budget, 0, h);
        col += used; budget -= used;
    }
    const char *p = picker.cur_path;
    if (*p == '/') p++;
    UINT32 seg_idx = 0;
    while (*p) {
        const char *seg = p;
        while (*p && *p != '/') p++;
        UINT32 seg_len = (UINT32)(p - seg);
        if (*p == '/') p++;
        if (seg_len == 0) continue;

        if (budget < 4) break;
        ui_draw_string(s, col, PATH_ROW, " > ", CGA_DARK_GRAY, CGA_BLUE);
        col += 3; budget -= 3;

        seg_idx++;
        BOOLEAN h = is_focus && (picker.path_highlight == seg_idx);
        UINT32 used = draw_breadcrumb_seg(s, col, seg, seg_len,
                                          budget, seg_idx, h);
        col += used; budget -= used;
        if (used == 0) break;
    }
    if (budget >= 2) {
        ui_draw_string(s, col, PATH_ROW, " >", CGA_DARK_GRAY, CGA_BLUE);
    }
}

static void draw_volume_row(surface_t *s)
{
    BOOLEAN is_focus = (picker.focus == FOCUS_VOLUME);
    UINT32 label_fg = is_focus ? CGA_YELLOW : CGA_WHITE;
    ui_draw_string(s, VOL_LABEL_COL, VOL_ROW, "Volume:", label_fg, CGA_BLUE);

    if (picker.vol_count == 0) {
        ui_draw_string(s, VOL_BRACKET_L, VOL_ROW,
                       "(no volumes detected)", CGA_LIGHT_GRAY, CGA_BLUE);
        return;
    }

    ui_draw_string(s, VOL_BRACKET_L, VOL_ROW, "[", CGA_WHITE, CGA_BLUE);
    ui_draw_string(s, VOL_BRACKET_R, VOL_ROW, "]", CGA_WHITE, CGA_BLUE);

    char raw[160];
    char shown[80];
    format_volume_row(picker.vol_selected, raw, sizeof(raw));
    truncate_value(shown, sizeof(shown), raw, VOL_VALUE_W);

    if (is_focus) {
        /* Active focus — light cyan bg highlight (Setup popup 톤). */
        ui_fill_rect(s,
                     VOL_VALUE_COL * UI_CELL_W, VOL_ROW * UI_CELL_H,
                     (VOL_VALUE_W + 1) * UI_CELL_W, UI_CELL_H,
                     CGA_LIGHT_CYAN);
        ui_draw_string(s, VOL_VALUE_COL, VOL_ROW, shown,
                       CGA_BLACK, CGA_LIGHT_CYAN);
        ui_draw_char(s, VOL_MARKER_COL * UI_CELL_W, VOL_ROW * UI_CELL_H,
                     0x1F, CGA_BLACK, CGA_LIGHT_CYAN);
    } else {
        /* Inactive — Path 의 breadcrumb 처럼 시안 글자만 (bg 없음). */
        ui_draw_string(s, VOL_VALUE_COL, VOL_ROW, shown,
                       CGA_LIGHT_CYAN, CGA_BLUE);
        ui_draw_char(s, VOL_MARKER_COL * UI_CELL_W, VOL_ROW * UI_CELL_H,
                     0x1F, CGA_LIGHT_CYAN, CGA_BLUE);
    }
}

static void draw_volume_dropdown(surface_t *s)
{
    if (!picker.vol_dropdown_open) return;
    UINT32 dx, dy, dw, dh, vis;
    dropdown_geometry(&dx, &dy, &dw, &dh, &vis);

    /* Single-line bordered popup, blue bg.  picker double-line 안에 끼는
     * sub-modal 이라 single-line 으로 시각 구분. */
    ui_draw_shadow_box(s, dx, dy, dw, dh,
                       CGA_WHITE, CGA_BLUE,
                       TRUE  /* inline_shadow */,
                       FALSE /* singleline */);

    /* 옵션 행. */
    for (UINT32 i = 0; i < vis; i++) {
        UINT32 idx = picker.vol_dropdown_scroll + i;
        if (idx >= picker.vol_count) break;
        UINT32 row = dy + 1 + i;
        BOOLEAN sel = (idx == picker.vol_dropdown_sel);
        fs_volume_info_t vinfo;
        BOOLEAN dis = (!EFI_ERROR(fs_volume_get_visible(idx, NULL, &vinfo)) &&
                       vinfo.disabled);
        UINT32 fg = dis ? CGA_DARK_GRAY : (sel ? CGA_BLACK : CGA_WHITE);
        UINT32 bg = sel ? CGA_LIGHT_CYAN : CGA_BLUE;
        if (sel) {
            ui_fill_rect(s,
                         (dx + 1) * UI_CELL_W, row * UI_CELL_H,
                         (dw - 2) * UI_CELL_W, UI_CELL_H, bg);
        }
        char raw[160], shown[80];
        format_volume_row(idx, raw, sizeof(raw));
        truncate_value(shown, sizeof(shown), raw, dw - 2);
        ui_draw_string(s, dx + 1, row, shown, fg, bg);
    }
}

static void draw_list_frame(surface_t *s)
{
    ui_draw_char(s, LIST_FRAME_L * UI_CELL_W, LIST_TOP_ROW * UI_CELL_H,
                 0xDA, CGA_WHITE, CGA_BLUE);
    ui_draw_char(s, LIST_FRAME_R * UI_CELL_W, LIST_TOP_ROW * UI_CELL_H,
                 0xBF, CGA_WHITE, CGA_BLUE);
    for (UINT32 c = LIST_FRAME_L + 1; c < LIST_FRAME_R; c++) {
        if (c == LIST_CENTER) continue;
        ui_draw_char(s, c * UI_CELL_W, LIST_TOP_ROW * UI_CELL_H,
                     0xC4, CGA_WHITE, CGA_BLUE);
    }
    ui_draw_char(s, LIST_CENTER * UI_CELL_W, LIST_TOP_ROW * UI_CELL_H,
                 0xC2, CGA_WHITE, CGA_BLUE);
    ui_draw_string(s, FILES_INNER + 1, LIST_TOP_ROW,
                   " Files ", CGA_YELLOW, CGA_BLUE);
    ui_draw_string(s, DIRS_INNER + 1, LIST_TOP_ROW,
                   " Directories ", CGA_YELLOW, CGA_BLUE);

    for (UINT32 r = LIST_FIRST_ROW; r <= LIST_FIRST_ROW + LIST_VISIBLE - 1; r++) {
        ui_draw_char(s, LIST_FRAME_L * UI_CELL_W, r * UI_CELL_H,
                     0xB3, CGA_WHITE, CGA_BLUE);
        ui_draw_char(s, LIST_CENTER * UI_CELL_W, r * UI_CELL_H,
                     0xB3, CGA_WHITE, CGA_BLUE);
        ui_draw_char(s, LIST_FRAME_R * UI_CELL_W, r * UI_CELL_H,
                     0xB3, CGA_WHITE, CGA_BLUE);
    }

    ui_draw_char(s, LIST_FRAME_L * UI_CELL_W, LIST_BOT_ROW * UI_CELL_H,
                 0xC0, CGA_WHITE, CGA_BLUE);
    ui_draw_char(s, LIST_FRAME_R * UI_CELL_W, LIST_BOT_ROW * UI_CELL_H,
                 0xD9, CGA_WHITE, CGA_BLUE);
    for (UINT32 c = LIST_FRAME_L + 1; c < LIST_FRAME_R; c++) {
        if (c == LIST_CENTER) continue;
        ui_draw_char(s, c * UI_CELL_W, LIST_BOT_ROW * UI_CELL_H,
                     0xC4, CGA_WHITE, CGA_BLUE);
    }
    ui_draw_char(s, LIST_CENTER * UI_CELL_W, LIST_BOT_ROW * UI_CELL_H,
                 0xC1, CGA_WHITE, CGA_BLUE);

    /* Scroll 표식 — visible 영역 밖에 항목이 더 있으면 ▲/▼ 로 표시.
     * 위치: 각 패널 프레임의 우측 모서리 cell (border 의 ─ 대체). */
    if (picker.file_scroll > 0) {
        ui_draw_char(s, (LIST_CENTER - 1) * UI_CELL_W,
                     LIST_TOP_ROW * UI_CELL_H,
                     0x1E /* ▲ */, CGA_LIGHT_CYAN, CGA_BLUE);
    }
    if (picker.file_scroll + LIST_VISIBLE < picker.file_count) {
        ui_draw_char(s, (LIST_CENTER - 1) * UI_CELL_W,
                     LIST_BOT_ROW * UI_CELL_H,
                     0x1F /* ▼ */, CGA_LIGHT_CYAN, CGA_BLUE);
    }
    if (picker.dir_scroll > 0) {
        ui_draw_char(s, (LIST_FRAME_R - 1) * UI_CELL_W,
                     LIST_TOP_ROW * UI_CELL_H,
                     0x1E, CGA_LIGHT_CYAN, CGA_BLUE);
    }
    if (picker.dir_scroll + LIST_VISIBLE < picker.dir_count) {
        ui_draw_char(s, (LIST_FRAME_R - 1) * UI_CELL_W,
                     LIST_BOT_ROW * UI_CELL_H,
                     0x1F, CGA_LIGHT_CYAN, CGA_BLUE);
    }
}

/* dual-pane preservation — sel 위치는 항상 보여줌.  active panel = 라이트
 * 시안 bg, inactive panel sel = 라이트 그레이 bg (echo). */
static void draw_files_row(surface_t *s, UINT32 row, UINT32 idx,
                           BOOLEAN active_sel, BOOLEAN passive_sel)
{
    UINT32 fg, bg;
    if (active_sel)       { fg = CGA_BLACK; bg = CGA_LIGHT_CYAN; }
    else if (passive_sel) { fg = CGA_BLACK; bg = CGA_LIGHT_GRAY; }
    else                  { fg = CGA_WHITE; bg = CGA_BLUE;       }

    ui_fill_rect(s,
                 FILES_INNER * UI_CELL_W, row * UI_CELL_H,
                 FILES_INNER_W * UI_CELL_W, UI_CELL_H, bg);
    if (idx >= picker.file_count) return;
    const fs_dirent_t *e = &picker.files[idx];

    UINT32 name_w = FILES_INNER_W - FILES_SIZE_W - 1;
    char name_buf[64];
    truncate_value(name_buf, sizeof(name_buf), e->name, name_w);
    ui_draw_string(s, FILES_INNER, row, name_buf, fg, bg);

    char sz[16];
    fmt_file_size(sz, sizeof(sz), e->size_bytes);
    UINT32 slen = (UINT32)s_len(sz);
    if (slen > FILES_SIZE_W) slen = FILES_SIZE_W;
    UINT32 sx = FILES_INNER + FILES_INNER_W - slen;
    ui_draw_string(s, sx, row, sz, fg, bg);
}

static void draw_dirs_row(surface_t *s, UINT32 row, UINT32 idx,
                          BOOLEAN active_sel, BOOLEAN passive_sel)
{
    UINT32 fg, bg;
    if (active_sel)       { fg = CGA_BLACK; bg = CGA_LIGHT_CYAN; }
    else if (passive_sel) { fg = CGA_BLACK; bg = CGA_LIGHT_GRAY; }
    else                  { fg = CGA_WHITE; bg = CGA_BLUE;       }

    ui_fill_rect(s,
                 DIRS_INNER * UI_CELL_W, row * UI_CELL_H,
                 DIRS_INNER_W * UI_CELL_W, UI_CELL_H, bg);
    if (idx >= picker.dir_count) return;
    const fs_dirent_t *e = &picker.dirs[idx];

    char tmp[80]; UINTN n = 0;
    if (n + 1 < sizeof(tmp)) tmp[n++] = '[';
    UINTN i = 0;
    while (e->name[i] && n + 2 < sizeof(tmp)) tmp[n++] = e->name[i++];
    if (n + 1 < sizeof(tmp)) tmp[n++] = ']';
    tmp[n] = 0;

    char shown[64];
    truncate_value(shown, sizeof(shown), tmp, DIRS_INNER_W);
    ui_draw_string(s, DIRS_INNER, row, shown, fg, bg);
}

static void draw_lists(surface_t *s)
{
    draw_list_frame(s);

    BOOLEAN files_focus = (picker.focus == FOCUS_FILES);
    BOOLEAN dirs_focus  = (picker.focus == FOCUS_DIRS);

    for (UINT32 i = 0; i < LIST_VISIBLE; i++) {
        UINT32 row = LIST_FIRST_ROW + i;
        UINT32 idx = picker.file_scroll + i;
        if (idx >= picker.file_count) {
            ui_fill_rect(s,
                         FILES_INNER * UI_CELL_W, row * UI_CELL_H,
                         FILES_INNER_W * UI_CELL_W, UI_CELL_H, CGA_BLUE);
            continue;
        }
        BOOLEAN at_sel = (idx == picker.file_selected);
        draw_files_row(s, row, idx,
                       at_sel && files_focus,
                       at_sel && !files_focus);
    }
    if (picker.file_count == 0) {
        const char *msg = "(no files)";
        UINT32 mlen = ui_strwidth_cells(msg);
        UINT32 mx = FILES_INNER + (FILES_INNER_W - mlen) / 2;
        /* Center vertically over LIST_VISIBLE rows.  LIST_VISIBLE/2
         * lands one row below center on even row counts (8 → row 4 of
         * 0..7); use (LIST_VISIBLE-1)/2 so the placeholder sits in
         * the visually central row regardless of the list height. */
        UINT32 my = LIST_FIRST_ROW + (LIST_VISIBLE - 1) / 2;
        ui_draw_string(s, mx, my, msg, CGA_DARK_GRAY, CGA_BLUE);
    }

    for (UINT32 i = 0; i < LIST_VISIBLE; i++) {
        UINT32 row = LIST_FIRST_ROW + i;
        UINT32 idx = picker.dir_scroll + i;
        if (idx >= picker.dir_count) {
            ui_fill_rect(s,
                         DIRS_INNER * UI_CELL_W, row * UI_CELL_H,
                         DIRS_INNER_W * UI_CELL_W, UI_CELL_H, CGA_BLUE);
            continue;
        }
        BOOLEAN at_sel = (idx == picker.dir_selected);
        draw_dirs_row(s, row, idx,
                      at_sel && dirs_focus,
                      at_sel && !dirs_focus);
    }
    if (picker.dir_count == 0) {
        const char *msg = "(no subdirs)";
        UINT32 mlen = ui_strwidth_cells(msg);
        UINT32 mx = DIRS_INNER + (DIRS_INNER_W - mlen) / 2;
        /* Center vertically over LIST_VISIBLE rows.  LIST_VISIBLE/2
         * lands one row below center on even row counts (8 → row 4 of
         * 0..7); use (LIST_VISIBLE-1)/2 so the placeholder sits in
         * the visually central row regardless of the list height. */
        UINT32 my = LIST_FIRST_ROW + (LIST_VISIBLE - 1) / 2;
        ui_draw_string(s, mx, my, msg, CGA_DARK_GRAY, CGA_BLUE);
    }
}

static void draw_filter_row(surface_t *s)
{
    BOOLEAN focus = (picker.focus == FOCUS_FILTER);
    UINT32 lab_fg = focus ? CGA_YELLOW : CGA_WHITE;
    ui_draw_string(s, FLT_LABEL_COL, FLT_ROW, "Filter:", lab_fg, CGA_BLUE);

    for (UINT8 i = 0; i < picker.valid_count; i++) {
        UINT8 fval = picker.valid_filters[i];
        UINT32 col = FLT_FIRST_COL + i * FLT_OPT_W;
        BOOLEAN is_active = (picker.filter == fval);
        BOOLEAN is_highlighted = focus && (picker.filter_highlight == i);

        char buf[24];
        buf[0] = '(';
        buf[1] = is_active ? '*' : ' ';
        buf[2] = ')';
        buf[3] = ' ';
        UINTN n = 4;
        const char *name = filter_name(fval);
        UINTN k = 0;
        while (name[k] && n + 1 < sizeof(buf)) buf[n++] = name[k++];
        buf[n] = 0;

        UINT32 fg = is_highlighted ? CGA_BLACK
                  : is_active      ? CGA_WHITE
                  :                  CGA_LIGHT_GRAY;
        UINT32 bg = is_highlighted ? CGA_LIGHT_CYAN : CGA_BLUE;

        if (is_highlighted) {
            UINT32 w = (UINT32)s_len(buf);
            ui_fill_rect(s, col * UI_CELL_W, FLT_ROW * UI_CELL_H,
                         w * UI_CELL_W, UI_CELL_H, bg);
        }
        ui_draw_string(s, col, FLT_ROW, buf, fg, bg);
    }
}

static void draw_button(surface_t *s, UINT32 col, UINT32 row,
                        const char *text, BOOLEAN focused)
{
    UINT32 fg = focused ? CGA_BLACK : CGA_WHITE;
    UINT32 bg = focused ? CGA_LIGHT_CYAN : CGA_BLUE;
    UINT32 w = (UINT32)s_len(text);
    ui_fill_rect(s, col * UI_CELL_W, row * UI_CELL_H,
                 w * UI_CELL_W, UI_CELL_H, bg);
    ui_draw_string(s, col, row, text, fg, bg);
}

static void draw_buttons_row(surface_t *s)
{
    UINT32 eject_col, ok_col, cancel_col;
    button_cols(&eject_col, &ok_col, &cancel_col);

    if (eject_col != NO_EJECT_COL) {
        draw_button(s, eject_col, BTN_ROW, g_rom_ctx ? BTN_CLEAR_TEXT : g_img_ctx ? BTN_DEFLT_TEXT : g_edid_ctx ? BTN_EDID_TEXT : BTN_EJECT_TEXT,
                    picker.focus == FOCUS_EJECT);
    }
    draw_button(s, ok_col, BTN_ROW, BTN_OK_TEXT,
                picker.focus == FOCUS_OK);
    draw_button(s, cancel_col, BTN_ROW, BTN_CANCEL_TEXT,
                picker.focus == FOCUS_CANCEL);
}

void ui_picker_rect_px(rect_t *r)
{
    r->x = PICKER_BOX_CX * UI_CELL_W;
    r->y = PICKER_BOX_CY * UI_CELL_H;
    r->w = (PICKER_BOX_W + 1) * UI_CELL_W;   /* + the shadow's cell, right and below */
    r->h = (PICKER_BOX_H + 1) * UI_CELL_H;
}

void ui_picker_draw_onto(surface_t *s, BOOLEAN over_guest)
{
    if (!picker.active) return;
    if (!s || !s->pixels) return;
    if (over_guest) {                        /* what the box and its shadow leave (two corner cells) shows the guest */
        rect_t r;
        ui_picker_rect_px(&r);
        ui_fill_rect(s, r.x, r.y, r.w, r.h, UI_TRANSPARENT);
    }

    ui_draw_shadow_box(s,
                       PICKER_BOX_CX, PICKER_BOX_CY,
                       PICKER_BOX_W,  PICKER_BOX_H,
                       CGA_WHITE, CGA_BLUE,
                       !over_guest /* inline_shadow — over the guest the compositor resolves it */,
                       TRUE  /* doubleline */);

    /* In-border 타이틀 overlay. */
    {
        UINT32 tlen = ui_strwidth_cells(picker.title);
        if (tlen > PICKER_BOX_W - 6) tlen = PICKER_BOX_W - 6;
        UINT32 padded_w = tlen + 2;
        UINT32 tx = PICKER_BOX_CX + (PICKER_BOX_W - padded_w) / 2;
        UINT32 row = PICKER_BOX_CY;
        ui_draw_char(s, tx * UI_CELL_W, row * UI_CELL_H,
                     ' ', CGA_YELLOW, CGA_BLUE);
        ui_draw_string(s, tx + 1, row, picker.title, CGA_YELLOW, CGA_BLUE);
        ui_draw_char(s, (tx + 1 + tlen) * UI_CELL_W, row * UI_CELL_H,
                     ' ', CGA_YELLOW, CGA_BLUE);
    }

    draw_volume_row(s);
    draw_path_row(s);
    draw_lists(s);
    draw_filter_row(s);
    draw_buttons_row(s);
    ui_draw_string(s, HELP_TAG_COL, HELP_TAG_ROW, HELP_TAG_TEXT, CGA_YELLOW, CGA_BLUE);

    /* Volume 드롭다운 popup — open 일 때만 위에 덮어 그림. */
    draw_volume_dropdown(s);
}
