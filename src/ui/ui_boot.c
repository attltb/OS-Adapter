/*
 * ui_boot.c — Vintage POST screen renderer.  See ui_boot.h.
 */

#include "ui/ui_boot.h"
#include <stdio.h>
#include <stdlib.h>   /* getenv — §setup-no-post */
#include "guest/machine.h"
#include "guest/bios/init.h"   /* the period ROM's own name (§post-period) */   /* the chipset in the BIOS ID line · period BIOS (§post-period) */
#include "ui/ui_draw.h"
#include "render/render_ctx.h"
#include "render/surface.h"
#include "render/present.h"
#include "render/fb.h"
#include "fs/bmp.h"
#include "config/setup_cfg.h"
#include "tools/serial.h"
#include "tools/tsc.h"
#include "ui/version.h"         /* OSA_VERSION — the POST title */
#include "guest/vga/vga_fonts.h"   /* vgafont14 — the EGA-resolution POST */

/* POST resolution (Boot ▶ POST Screen ▶ Settings · setup_cfg post_res).  The real
 * Award v4.51PG main POST screen is 640x350 — EGA mode 10h, 80x25 cells of 8x14
 * with the Energy Star logo (measured 2026-11-18, p65up5 + real VBIOS, MODESET_
 * DUMP) — and that is the default; 720x400 (VGA text, 9x16) is the other choice. */
static UINT32 g_cw = UI_CELL_W, g_ch = UI_CELL_H;
static UINT32 g_sw = HYPERVISOR_SURFACE_W, g_sh = HYPERVISOR_SURFACE_H;
static BOOLEAN g_ega;
/* §setup-no-post — Setup opened from OS Adapter Manager's Settings… (OSA_SETUP_ONLY),
 * and the Manager itself (OSA_MANAGER — §mgr-no-post):
 * the machine is not booting, so there is no POST to watch (user 2026-11-24).  The
 * bring-up work still runs; only the drawing is dropped — the screen stays BOOT_BG
 * until Setup takes it. */
static BOOLEAN g_hidden;

/* Is this run's POST screen drawn at all?  Not when there is no POST to watch
 * (the Manager · Setup from its Settings…), not when the POST style is not
 * Award (the only style this screen draws), and not on a period-BIOS machine
 * unless Boot ▶ POST Screen ▶ Settings ▶ With a Period BIOS = Show (§post-period —
 * that BIOS draws its own).  vmm_main asks the same question to skip the
 * memory count-up and the dwell. */
BOOLEAN ui_boot_hidden(void)
{
    const char *m = getenv("OSA_MANAGER");
    if (getenv("OSA_SETUP_ONLY") || (m && atoi(m) > 0)) return TRUE;
    if (getenv("OSA_S3_RESUME")) return TRUE;   /* §s3-carry — an S3 wake: the BIOS resumes, no POST */
    const setup_cfg_t *c = setup_cfg_get();
    if (c && c->post_style != 0) return TRUE;                  /* 0 = Award */
    if (machine_get()->system_rom == MACHINE_ROM_PERIOD_AWARD && !(c && c->post_with_period_bios))
        return TRUE;
    return FALSE;
}

static void boot_str(UINT32 col, UINT32 row, const char *str, UINT32 fg, UINT32 bg)
{
    if (g_hidden) return;
    if (!g_ega) { ui_draw_string(&hypervisor_surface, col, row, str, fg, bg); return; }
    surface_t *sf = &hypervisor_surface;
    if (!sf->pixels) return;
    for (UINT32 c = col; str && *str; str++, c++) {
        UINT32 px = c * g_cw, py = row * g_ch;
        if (px + g_cw > g_sw || py + g_ch > g_sh) break;
        const UINT8 *gl = &vgafont14[(UINT8)*str * 14u];
        for (UINT32 y = 0; y < g_ch; y++) {
            UINT32 *d = sf->pixels + (UINTN)(py + y) * sf->stride + px;
            for (UINT32 x = 0; x < g_cw; x++) d[x] = (gl[y] & (0x80u >> x)) ? fg : bg;
        }
    }
}

/* 80x25 grid 분할:
 *   line 0       blank top margin (Award POST 가 첫 줄을 비우는 컨벤션)
 *   line 1..2    header (로고 + 타이틀 텍스트)
 *   line 3..22   body (메시지 누적, 20 라인)
 *   line 23..24  bottom slot ("Press DEL to enter SETUP" + 빌드 ID)
 *
 * 우상단 cert mark (col ~68..79, row 1..5) 는 위 영역에 시각적으로
 * 겹치지만, 본문 라인이 우측까지 뻗지 않으므로 (BOOT_BODY_MAX_COL 으로
 * 좌측 절반만 사용) 충돌하지 않는다.  레퍼런스 Award POST 도 같은 방식 —
 * cert mark 가 "위에 떠 있는 배경" 으로 느껴지는 핵심 장치. */
#define BOOT_BODY_FIRST_LINE   3
#define BOOT_BODY_LAST_LINE    22

/* 본문 라인의 우측 한계 col.  레퍼런스 Award v4.5x 도 화면 좌측 ~55 col
 * 만 사용해 우상단 cert mark 영역을 침범하지 않음.  dots + status 도 이
 * 안에서 정렬. */
#define BOOT_BODY_MAX_COL      55

/* 자산 픽셀 위치 / 버퍼 상한.  버퍼 상한을 자산 실제 크기보다 크게
 * 잡아 추후 디자인 교체 시 리빌드 없이 자산 파일만 갱신 가능 (단 상한
 * 초과 시 bmp_load 가 BUFFER_TOO_SMALL → silent skip). */
#define LOGO_BUF_W   64      /* shown: 40 (5 cells of 8) - the title text starts there; Setup says 40x32 */
#define LOGO_BUF_H   32
#define MARK_BUF_W   128
#define MARK_BUF_H   80

/* 로고: 좌측은 col 0 flush (본문 leading edge 와 정렬), 위는 row 1
 * 부터 시작 (row 0 은 Award 식 blank top margin). */
#define LOGO_PX_X    0
#define LOGO_PX_Y    g_ch

/* Cert mark: 상단은 한 cell 여백, 우측은 한 cell + 10 px 추가 — 우상단
 * 모서리에 너무 붙지 않게. */
#define MARK_PX_PAD_X  (g_cw + 10)
#define MARK_PX_PAD_Y  g_ch

/* "label   ... STATUS" 정렬 — Award v4.5x 컨벤션:
 *   - dots 는 항상 정확히 3개 ("...")
 *   - dots 다음 한 칸 공백 후 status
 *   - dots 의 시작 col 은 고정 (BOOT_DOTS_COL).  label 은 그 col 까지
 *     공백으로 right-pad — 결과적으로 dots/status 의 시작점이 모든 행에서
 *     수직 정렬.
 *   - label 이 BOOT_DOTS_COL 을 넘기면 한 칸 공백 띄고 dots 직접 — 정렬
 *     무너지지만 자르지 않음.
 *   - 현재 가장 긴 라벨 "  Initializing Virtual Device Backends" 가 38 col,
 *     status "FAIL" 4 col, dots+space 4 col → BOOT_DOTS_COL = 40 이면
 *     모든 라벨이 정렬 안에 들어감 (BOOT_BODY_MAX_COL 55 도 여유). */
#define BOOT_DOTS_COL          40

/* 색 — CGA #07 (0xAAAAAA) on black.  Award/AMI 1990s POST 표준. */
#define BOOT_FG  CGA_LIGHT_GRAY
#define BOOT_BG  CGA_BLACK

/* 본문 라인 cursor. */
static UINT32  next_line;
static UINT32  cur_col;
static BOOLEAN initialized;

/* 자산 픽셀 버퍼 — 부팅 1회 load.  reset 후에도 유지. */
static UINT32 logo_pixels[LOGO_BUF_W * LOGO_BUF_H];
static UINT32 mark_pixels[MARK_BUF_W * MARK_BUF_H];
static UINT32 logo_w, logo_h;
static UINT32 mark_w, mark_h;
static BOOLEAN logo_loaded;
static BOOLEAN mark_loaded;
static BOOLEAN chrome_drawn;

/* POST 화면이 현재 활성(화면에 떠 있어야 하는) 상태인가.  ui_boot_init 에서
 * 켜지고 ui_boot_done (게스트로 핸드오프) 에서 꺼진다.  compositor 의
 * ui_layer() 가 이걸 보고 POST 동안 LAYER_HYPERVISOR_ONLY 를 반환 — 베어메탈
 * ui.c 는 자체 UI_MODE 로직을 쓰므로 이 플래그를 참조하지 않아 무영향. */
static BOOLEAN boot_active;

static UINT32 ui_boot_strlen(const char *s)
{
    UINT32 n = 0;
    while (s && s[n]) n++;
    return n;
}

static void mark_row_dirty(UINT32 row)
{
    surface_dirty_mark(&hypervisor_surface,
                       row * g_ch, g_ch);
}

/* 픽셀 블롭을 surface 에 1:1 blit (clipping 포함, alpha blend 없음). */
static void blit_pixels(surface_t *s, UINT32 dst_x, UINT32 dst_y,
                        const UINT32 *src, UINT32 src_w, UINT32 src_h)
{
    if (g_hidden || !s || !s->pixels || !src) return;
    if (dst_x >= s->w || dst_y >= s->h) return;

    UINT32 w = src_w;
    UINT32 h = src_h;
    if (dst_x + w > s->w) w = s->w - dst_x;
    if (dst_y + h > s->h) h = s->h - dst_y;

    for (UINT32 y = 0; y < h; y++) {
        UINT32       *drow = s->pixels + (UINTN)(dst_y + y) * s->stride + dst_x;
        const UINT32 *srow = src + (UINTN)y * src_w;
        for (UINT32 x = 0; x < w; x++) drow[x] = srow[x];
    }
}

/* __DATE__ 의 "Mmm DD YYYY" → "MM/DD/YY" 로 변환.  out 은 9 바이트 이상. */
static void format_date_award(char out[9])
{
    static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    const char *d = __DATE__;
    int mm = 0;
    for (int i = 0; i < 12; i++) {
        if (d[0] == months[i*3]   &&
            d[1] == months[i*3+1] &&
            d[2] == months[i*3+2]) { mm = i + 1; break; }
    }
    int dd_hi = (d[4] == ' ') ? 0 : (d[4] - '0');
    int dd    = dd_hi * 10 + (d[5] - '0');
    int yy    = (d[9] - '0') * 10 + (d[10] - '0');
    out[0] = '0' + (mm / 10);
    out[1] = '0' + (mm % 10);
    out[2] = '/';
    out[3] = '0' + (dd / 10);
    out[4] = '0' + (dd % 10);
    out[5] = '/';
    out[6] = '0' + (yy / 10);
    out[7] = '0' + (yy % 10);
    out[8] = 0;
}

static void draw_bottom_slot(void)
{
    /* Row 23: "Press DEL to enter SETUP", 좌측 정렬.  Award 식으로 DEL 만
     * CGA_WHITE 강조 (주위 회색과 대비). */
    boot_str( 0, 23, "Press ",
                   BOOT_FG, BOOT_BG);
    boot_str( 6, 23, "DEL",
                   CGA_WHITE, BOOT_BG);
    boot_str( 9, 23, " to enter SETUP",
                   BOOT_FG, BOOT_BG);

    /* Row 24: Award 식 BIOS POST 문자열, 좌측 정렬.
     * 형식: MM/DD/YY-CHIPSET,SUPERIO-OEMID-REV
     *   - 칩셋: i440FX (SeaBIOS 가상 노스브리지) + PIIX3 (사우스).
     *   - OEMID: UD000001 (OS Adapter prefix + 시리얼 — Award 의 2A* prefix
     *     충돌 회피).  추후 git short hash 로 대체 가능.
     *   - REV: 빌드 카운터.  현재 00 고정. */
    char date[9];
    format_date_award(date);
    char build_id[64];
    UINT32 n = 0;
    for (UINT32 i = 0; date[i] && n < sizeof(build_id) - 1; i++)
        build_id[n++] = date[i];
    /* The chipset part follows the machine's (§post-chipset, 2026-11-24): the real
     * 486 board's Award 4.51G prints «11/19/97-SIS-85C471-I486SV2GC-00» (86Box,
     * vli486sv2g) — the chipset and our OEM id, never another board's. */
    const char *tail = machine_get()->chipset == MACHINE_CHIPSET_SIS471    ? "-SIS-85C471-UD000001-00"
                     : machine_get()->chipset == MACHINE_CHIPSET_I845_ICH2 ? "-i845,ICH2-UD000001-00"
                     :                                                       "-i440FX,PIIX3-UD000001-00";
    for (UINT32 i = 0; tail[i] && n < sizeof(build_id) - 1; i++)
        build_id[n++] = tail[i];
    build_id[n] = 0;
    boot_str(0, 24,
                   build_id, BOOT_FG, BOOT_BG);

    surface_dirty_mark(&hypervisor_surface,
                       23 * g_ch, 2 * g_ch);
}

BOOLEAN ui_boot_size(UINT32 *w, UINT32 *h)
{
    if (g_hidden || !initialized) return FALSE;
    *w = g_sw; *h = g_sh;
    return TRUE;
}

void ui_boot_init(void)
{
    /* §mgr-no-post: the Manager has no machine and no POST either — but ui_init() still
     * runs this, and draw_bottom_slot() used to put «Press DEL to enter SETUP» + the
     * Award chipset string on hypervisor_surface, which DRM scans out as the first frame
     * before the Manager draws (seen on real hardware 2026-11-24). */
    g_hidden = ui_boot_hidden();
    surface_clear(&hypervisor_surface, BOOT_BG);
    {
        const setup_cfg_t *c = setup_cfg_get();
        g_ega = !c || c->post_res == 0;
        g_cw = g_ega ? 8 : UI_CELL_W;  g_ch = g_ega ? 14 : UI_CELL_H;
        g_sw = 80 * g_cw;              g_sh = 25 * g_ch;
    }
    surface_set_used(&hypervisor_surface, g_sw, g_sh);

    next_line  = BOOT_BODY_FIRST_LINE;
    cur_col    = 0;
    initialized = TRUE;
    chrome_drawn = FALSE;
    boot_active  = TRUE;

    /* DEL 힌트 + 빌드 ID 는 메타 의존 X — ui_init 시점에 곧장 표시.
     * 헤더 (로고 / 마크 / 타이틀) 는 ui_boot_draw_chrome 호출 시. */
    draw_bottom_slot();

    serial_print("[ui_boot] vintage POST surface initialized\n");
}

/* 헤더 배치 — 메타 마운트된 상태에서 호출.  자산 누락 / cert mark Off
 * 면 그 슬롯만 silent skip, 나머지는 그대로. */
static void chrome_paint(void);

/* The pictures Setup names, the ones not read yet. */
static void chrome_load(void)
{
    /* 로고 — 항상 시도. */
    /* The image Boot ▶ POST Screen ▶ Settings names (none) = no logo;
     * (auto) = OS Adapter's own, the install's ASSETS/LOGO.BMP. */
    const setup_cfg_t *pc = setup_cfg_get();
    const char *logo_ref = pc ? pc->post_logo : POST_LOGO_AUTO;
    if (!logo_loaded && logo_ref[0] &&
        !EFI_ERROR(!strcmp(logo_ref, POST_LOGO_AUTO)
                   ? bmp_load_asset("/ASSETS/LOGO.BMP", logo_pixels, sizeof(logo_pixels), &logo_w, &logo_h)
                   : bmp_load_ref(logo_ref, logo_pixels, sizeof(logo_pixels), &logo_w, &logo_h)))
        logo_loaded = TRUE;

    /* 인증 마크 — Boot ▶ POST Screen ▶ Settings 의 Cert Mark 그림 (기본 (none) ·
     * 사용자가 고른 것만 — 2026-12-20 사용자 · (none) 이면
     * 안 그림 — 옛 Show Cert Mark 토글은 그 (none) 으로 합쳤다, 11-18). */
    const setup_cfg_t *cfg = setup_cfg_get();
    {
        const char *mark_ref = cfg ? cfg->post_mark : "";
        if (!mark_loaded && mark_ref[0] &&
            !EFI_ERROR(bmp_load_ref(mark_ref, mark_pixels, sizeof(mark_pixels), &mark_w, &mark_h)))
            mark_loaded = TRUE;
    }
}

void ui_boot_draw_chrome(void)
{
    if (!initialized) ui_boot_init();
    if (chrome_drawn) return;       /* idempotent */
    chrome_load();
    chrome_paint();
    chrome_drawn = TRUE;
    serial_printf("[ui_boot] chrome drawn (logo=%d mark=%d)\n",
                  (INT64)logo_loaded, (INT64)mark_loaded);
}

void ui_boot_late_pictures(void)
{
    if (!chrome_drawn) return;
    const BOOLEAN l = logo_loaded, m = mark_loaded;
    chrome_load();
    if (l == logo_loaded && m == mark_loaded) return;
    chrome_paint();
    serial_printf("[ui_boot] pictures from the host's volumes drawn (logo=%d mark=%d)\n",
                  (INT64)logo_loaded, (INT64)mark_loaded);
}

static void chrome_paint(void)
{
    /* 로고 좌상단 blit. */
    if (logo_loaded)
        blit_pixels(&hypervisor_surface, LOGO_PX_X, LOGO_PX_Y,
                    logo_pixels, logo_w, logo_h);

    /* 타이틀 텍스트 — 로고 우측, row 1/2 (row 0 은 blank top margin).
     * Award v4.5x 의
     *   Award Modular BIOS v4.51PG, An Energy Star Ally
     *   Copyright (C) 1984-97, Award Software, Inc.
     * 골격을 그대로 모방.  "Modular" 는 1990s Award 빌드 아키텍처 명칭의
     * 시대 클리셰 차용.
     * 두 줄 모두 col 5..51 정도라 col 68+ 의 cert mark 와 충돌하지 않음. */
    /* §post-period (2026-11-24 user): on a period-BIOS machine this screen is not
     * the BIOS — it is the app before the board's own ROM, which draws its own POST
     * next.  So the title names that ROM instead of claiming to be a BIOS powered
     * by SeaBIOS (shown only with With a Period BIOS = Show). */
    if (machine_get()->system_rom == MACHINE_ROM_PERIOD_AWARD) {
        char rom[48], title[96];
        if (bios_period_rom_name(rom, sizeof rom))
            snprintf(title, sizeof title, "OS Adapter v" OSA_VERSION ", Booting %s", rom);
        else
            snprintf(title, sizeof title, "OS Adapter v" OSA_VERSION ", Booting the board's own BIOS");
        boot_str(5, 1, title, BOOT_FG, BOOT_BG);
    } else
        boot_str(5, 1,
                       "OS Adapter Modular BIOS v" OSA_VERSION ", Powered by SeaBIOS",
                       BOOT_FG, BOOT_BG);
    {
        /* Copyright 의 연도는 __DATE__ ("Mmm DD YYYY") 에서 추출 — 매년
         * 빌드 후 자동 갱신. */
        char copy[64];
        const char *prefix = "Copyright (C) ";
        const char *suffix = ", OS Adapter Project";
        const char *date   = __DATE__;
        UINT32 n = 0;
        for (UINT32 i = 0; prefix[i] && n < sizeof(copy) - 1; i++)
            copy[n++] = prefix[i];
        for (int i = 7; i <= 10 && n < sizeof(copy) - 1; i++)
            copy[n++] = date[i];
        for (UINT32 i = 0; suffix[i] && n < sizeof(copy) - 1; i++)
            copy[n++] = suffix[i];
        copy[n] = 0;
        boot_str(5, 2, copy, BOOT_FG, BOOT_BG);
    }

    /* 인증 마크 우상단 blit (loaded 일 때만).  상단 + 우측 한 cell 여백. */
    if (mark_loaded) {
        UINT32 mx = (g_sw >= mark_w + MARK_PX_PAD_X)
                    ? (g_sw - mark_w - MARK_PX_PAD_X) : 0;
        UINT32 my = MARK_PX_PAD_Y;
        blit_pixels(&hypervisor_surface, mx, my,
                    mark_pixels, mark_w, mark_h);
    }

    /* Chrome dirty 영역 — 헤더 텍스트 (row 1..2 = 32 px) 와 cert mark
     * (row 1 부터 60 px → row 4 까지) 를 모두 덮도록 row 0..5 (96 px)
     * 까지 mark.  본문 row 3 은 cert mark 와 시각 위치는 겹치나 본문이
     * 좌측 ~55 col 까지만 사용하므로 cert mark 픽셀 영역 (col 68+) 과
     * 충돌하지 않음. */
    surface_dirty_mark(&hypervisor_surface, 0, 6 * g_ch);
}

void ui_boot_log(const char *msg)
{
    if (!initialized) ui_boot_init();
    if (!msg) msg = "";

    /* serial mirror — host 로그로도 확인 가능 (디버깅 용). */
    serial_printf("[POST] %s\n", msg);

    if (next_line > BOOT_BODY_LAST_LINE) {
        /* 본문 가득 — silent drop 후 serial 로만 흔적.  R2f 에서 메시지
         * 카운트 후 정책 (압축 / 스크롤 / GAP 정리) 결정. */
        serial_printf("[ui_boot] body full, dropped: %s\n", msg);
        return;
    }

    UINT32 cy = next_line;
    boot_str(0, cy, msg, BOOT_FG, BOOT_BG);
    cur_col   = ui_boot_strlen(msg);
    if (cur_col > UI_COLS) cur_col = UI_COLS;
    next_line = cy + 1;

    mark_row_dirty(cy);
}

/* row 'cy' 의 col 'lcol' 위치부터 dot-leader 를 그리고 status_col 을
 * 반환.  lcol 은 호출 직전에 그려진 label 의 끝 col.  공통 정렬 로직 —
 * log_status_append (last-row append) / log_pending (advance) 양쪽이 사용. */
static UINT32 draw_dot_leader(UINT32 cy, UINT32 lcol)
{
    UINT32 dots_col;
    if (lcol < BOOT_DOTS_COL) {
        char pad[BOOT_DOTS_COL + 1];
        UINT32 sp = BOOT_DOTS_COL - lcol;
        for (UINT32 i = 0; i < sp; i++) pad[i] = ' ';
        pad[sp] = 0;
        boot_str(lcol, cy,
                       pad, BOOT_FG, BOOT_BG);
        dots_col = BOOT_DOTS_COL;
    } else {
        /* label 이 너무 길어 BOOT_DOTS_COL 을 넘김 — 1 칸 띄고 dots 직접. */
        boot_str(lcol, cy,
                       " ", BOOT_FG, BOOT_BG);
        dots_col = lcol + 1;
    }
    boot_str(dots_col, cy,
                   "... ", BOOT_FG, BOOT_BG);
    return dots_col + 4;
}

/* status_col 위치에 status 텍스트를 그린다 — BOOT_BODY_MAX_COL 으로 클램프.
 * 실제로 그려진 길이를 반환 (호출자가 cursor 갱신 시 사용). */
static UINT32 draw_status_text(UINT32 cy, UINT32 status_col, const char *status)
{
    UINT32 status_len = ui_boot_strlen(status);
    if (status_col + status_len > BOOT_BODY_MAX_COL)
        status_len = (BOOT_BODY_MAX_COL > status_col)
                     ? (BOOT_BODY_MAX_COL - status_col) : 0;
    if (status_len == 0) return 0;
    char buf[BOOT_BODY_MAX_COL + 1];
    for (UINT32 i = 0; i < status_len; i++) buf[i] = status[i];
    buf[status_len] = 0;
    boot_str(status_col, cy,
                   buf, BOOT_FG, BOOT_BG);
    return status_len;
}

/* 직전 라인 끝에 "<padding>... <status>" append.  Award v4.5x 식 — dots
 * 는 항상 3개 고정, 시작 col 은 BOOT_DOTS_COL 에 고정.  label 은 그
 * 사이를 공백으로 채워 정렬. */
static void log_status_append(const char *status)
{
    if (next_line == BOOT_BODY_FIRST_LINE) return;  /* 직전 라인 없음 */
    UINT32 cy = next_line - 1;

    UINT32 status_col = draw_dot_leader(cy, cur_col);
    cur_col = status_col + draw_status_text(cy, status_col, status);

    mark_row_dirty(cy);
}

void ui_boot_log_ok(void)
{
    log_status_append("OK");
}

void ui_boot_log_fail(void)
{
    log_status_append("FAIL");
}

void ui_boot_log_result(const char *result)
{
    if (!result) result = "";
    log_status_append(result);
}

void ui_boot_log_pending(const char *label)
{
    if (!initialized) ui_boot_init();
    if (!label) label = "";

    serial_printf("[POST] %s ...\n", label);

    if (next_line > BOOT_BODY_LAST_LINE) {
        serial_printf("[ui_boot] body full, dropped: %s\n", label);
        return;
    }

    UINT32 cy = next_line;
    boot_str(0, cy, label, BOOT_FG, BOOT_BG);
    UINT32 lcol = ui_boot_strlen(label);
    if (lcol > UI_COLS) lcol = UI_COLS;

    UINT32 status_col = draw_dot_leader(cy, lcol);
    cur_col   = status_col;
    next_line = cy + 1;

    mark_row_dirty(cy);
}

/* row 'cy' 의 BOOT_DOTS_COL+4 col 에 'status' stamp.  pending 으로 미리
 * 그려둔 라인의 OK/FAIL 자리를 채운다. */
static void log_status_at(UINT32 cy, const char *status)
{
    if (!initialized) return;
    if (cy < BOOT_BODY_FIRST_LINE || cy > BOOT_BODY_LAST_LINE) return;

    UINT32 status_col = BOOT_DOTS_COL + 4;
    /* status 자리를 검정으로 한 번 지운 뒤 새로 그려 잔상 방지 — pending
     * 시 비워뒀으나 향후 OK→FAIL 전환 같은 갱신도 안전. */
    ui_fill_rect(&hypervisor_surface,
                 status_col * g_cw, cy * g_ch,
                 (BOOT_BODY_MAX_COL - status_col) * g_cw, g_ch,
                 BOOT_BG);
    draw_status_text(cy, status_col, status);

    mark_row_dirty(cy);
}

void ui_boot_log_ok_at(UINT32 row)
{
    log_status_at(row, "OK");
}

void ui_boot_log_fail_at(UINT32 row)
{
    log_status_at(row, "FAIL");
}

void ui_boot_log_blank(void)
{
    if (!initialized) ui_boot_init();
    if (next_line > BOOT_BODY_LAST_LINE) return;
    next_line++;
    cur_col = 0;
}

UINT32 ui_boot_last_row(void)
{
    return (next_line > BOOT_BODY_FIRST_LINE) ? next_line - 1
                                              : BOOT_BODY_FIRST_LINE;
}

void ui_boot_log_at(UINT32 row, const char *msg)
{
    if (!initialized) ui_boot_init();
    if (!msg) msg = "";

    /* Caller invokes this many times per second for in-place counters
     * (Memory Test progress etc.) — no serial mirror, would just spam
     * the host log with redundant lines. */

    /* Erase existing pixels in body width band. */
    ui_fill_rect(&hypervisor_surface,
                 0, row * g_ch,
                 BOOT_BODY_MAX_COL * g_cw, g_ch,
                 BOOT_BG);

    /* Redraw text. */
    boot_str(0, row, msg, BOOT_FG, BOOT_BG);

    surface_dirty_mark(&hypervisor_surface,
                       row * g_ch, g_ch);
}

static UINT64 g_first_present_tsc;

void ui_boot_present(void)
{
    if (!fb.initialized) return;
    if (g_first_present_tsc == 0) g_first_present_tsc = tsc_rdtsc();
    present_now();
}

UINT64 ui_boot_first_present_tsc(void) { return g_first_present_tsc; }

/* POST 끝 — 게스트 화면으로 핸드오프.  이후 ui_layer() 가 다시 게스트
 * 레이어를 반환하도록 boot_active 를 내린다. */
void ui_boot_done(void) { boot_active = FALSE; }

BOOLEAN ui_boot_active(void) { return boot_active; }
