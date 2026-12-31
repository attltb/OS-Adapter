#ifndef UI_DRAW_H
#define UI_DRAW_H

#include "render/surface.h"

/*
 * ui_draw.h — hypervisor UI 전용 그리기 primitive.
 *
 * surface_t 에 대한 저수준 fill / glyph / box 연산.  VGA 렌더러와 달리
 * 9×16 cell (8×16 vgafont16 + 9th column) 과 CGA 16 색 팔레트를 고정으로
 * 쓴다.  AMI BIOS Setup 미감의 최소 구성 요소.
 *
 * 좌표계는 surface 의 픽셀 좌표계 (좌상 원점).  used_rect 는 호출자가
 * 필요한 시점에 직접 surface_set_used 로 관리한다.
 */

/* ---- CGA 16색 팔레트 (0x00RRGGBB) ------------------------------ */
/* 근사값 — IBM CGA/EGA 표준 팔레트.  강조색은 intensity bit 가 설정된
 * 8 이상 인덱스.  노랑(14) 은 EGA/VGA 표준으로 CGA 의 갈색(14) 을
 * 교체한 값. */
#define CGA_BLACK         0x00000000u
#define CGA_BLUE          0x000000AAu
#define CGA_GREEN         0x0000AA00u
#define CGA_CYAN          0x0000AAAAu
#define CGA_RED           0x00AA0000u
#define CGA_MAGENTA       0x00AA00AAu
#define CGA_BROWN         0x00AA5500u
#define CGA_LIGHT_GRAY    0x00AAAAAAu
#define CGA_DARK_GRAY     0x00555555u
#define CGA_LIGHT_BLUE    0x005555FFu
#define CGA_LIGHT_GREEN   0x0055FF55u
#define CGA_LIGHT_CYAN    0x0055FFFFu
#define CGA_LIGHT_RED     0x00FF5555u
#define CGA_LIGHT_MAGENTA 0x00FF55FFu
#define CGA_YELLOW        0x00FFFF55u
#define UI_LOG_KERNEL     0x00FFA050u   /* not CGA: the kernel's lines in the log (Host Log · log screens) */
#define CGA_WHITE         0x00FFFFFFu

/* ---- Cell metrics ------------------------------------------------- */
#define UI_CELL_W   9
#define UI_CELL_H   16
#define UI_COLS     80
#define UI_ROWS     25

/* ---- Primitive ---------------------------------------------------- */

/* (x, y, w, h) 영역을 color 로 채움. surface 경계에 클립. */
void ui_fill_rect(surface_t *s,
                  UINT32 x, UINT32 y, UINT32 w, UINT32 h,
                  UINT32 color);

/* 9×16 cell 에 문자 1 개 렌더. vgafont16 사용.
 * 0xC0–0xDF 는 9번째 열이 8번째 열과 동일 (VGA line graphics 규칙),
 * 그 외는 배경색.  (px, py) 는 cell 의 좌상 픽셀 좌표. */
void ui_draw_char(surface_t *s,
                  UINT32 px, UINT32 py,
                  UINT8 ch, UINT32 fg, UINT32 bg);

/* 9×16 cell 기반으로 문자열 렌더.  (cx, cy) 는 격자 좌표 (문자 단위).
 * 종결 NUL 전까지 또는 surface 오른쪽 끝까지.
 *
 * 입력은 UTF-8.  ASCII (< 0x80) 와 자주 쓰이는 punctuation (em/en-dash,
 * smart quote, bullet, ellipsis, °/±/½ 등) 은 VGA 폰트 (CP437), 그 밖의 BMP
 * 코드포인트는 Unifont — 전각 (한글 · CJK · 가나) 은 2 cell, 결합 문자는 0
 * (앞 cell 에 겹침).  BMP 밖 · 글리프 없는 코드포인트는 '?'. */
void ui_draw_string(surface_t *s,
                    UINT32 cx, UINT32 cy,
                    const char *str, UINT32 fg, UINT32 bg);

/* UTF-8 문자열의 cell 폭 (전각 2 · 결합 0).  decode 실패 바이트는 1 cell.  중심 정렬 등
 * 레이아웃 산수에서 byte 길이 (strlen) 대신 사용한다. */
UINT32 ui_strwidth_cells(const char *str);

/* UTF-8 byte sequence (p[0..3] 까지) → codepoint.  소비된 byte 수 (1..4) 반환.
 * malformed 시 1 byte 소비, U+FFFD 반환.  ui_draw_string 내부에서 쓰는
 * 디코더와 동일 구현 — non-string 출처 (ring buffer 등) 에서 글자 단위로
 * 끊을 때 사용. */
UINT32 ui_decode_utf8(const unsigned char *p, UINT32 *cp_out);

/* ---- Unicode (GNU Unifont past ASCII / CP437 — third_party/unifont) --------
 * Strings are UTF-8.  A code point takes 1 cell (ASCII, CP437-mapped, 8×16
 * Unifont glyphs), 2 cells (16×16 — Hangul, CJK, kana, full-width forms) or 0
 * (combining marks, drawn over the cell before).  Decomposed Hangul (NFD) is
 * composed into syllables when read. */
/* Next code point of p, composing conjoining Hangul L V (T); bytes consumed. */
UINT32  ui_next_cp(const unsigned char *p, UINT32 *cp_out);
UINT32  ui_cp_cells(UINT32 cp);
BOOLEAN ui_cp_is_combining(UINT32 cp);
/* Draw one code point at pixel (px, py); returns the cells it took (1 or 2). */
UINT32  ui_draw_cp(surface_t *s, UINT32 px, UINT32 py, UINT32 cp, UINT32 fg, UINT32 bg);
/* Bytes of the longest prefix of str that fits max_cells (never splits a
 * character); *cells_out = its width. */
UINTN   ui_utf8_fit(const char *str, UINT32 max_cells, UINT32 *cells_out);

/* Glyph bits of a code point (16 rows; *width_px 8 = a byte a row, 16 = two
 * bytes big-endian) — the VGA font / Unifont choice ui_draw_cp makes.  For ui_gfx. */
const UINT8 *ui_glyph_bits(UINT32 cp, UINT32 *width_px);

/* Codepoint → CP437 byte.  ASCII 그대로 통과, 자주 쓰이는 punctuation /
 * 화살표는 가까운 CP437, 그 외는 '?'.  ui_draw_char 에 넘길 byte 산출용. */
UINT8 ui_cp_to_cp437(UINT32 cp);

/* 더블라인/싱글라인 박스 테두리를 격자 좌표로 그림.
 * 내부는 bg 로 채우고, 오른쪽·아래 1 cell shadow 추가 (TV shadowAttr 0x08
 * 의 픽셀 모드 근사 — 어두운 dst 는 살짝 밝아지고 밝은 dst 는 어두워짐).
 *
 *   inline_shadow = FALSE → shadow cell 을 UI_SHADOW sentinel 로 채워
 *                            compositor 가 합성 시점에 dst (게스트) 픽셀
 *                            보고 resolve.  hypervisor_surface 같은
 *                            offscreen 에서 사용.
 *   inline_shadow = TRUE  → dst 픽셀을 직접 읽어 즉시 resolve.
 *                            composite 같은 online surface (모달/토스트)
 *                            에서 사용.
 *
 * doubleline = TRUE → ╔═╗, FALSE → ┌─┐. */
void ui_draw_shadow_box(surface_t *s,
                        UINT32 cx, UINT32 cy,
                        UINT32 cw, UINT32 ch,
                        UINT32 border_color, UINT32 bg,
                        BOOLEAN inline_shadow,
                        BOOLEAN doubleline);

/* ---- GUI primitive (cell-grid 와 무관한 자유 픽셀 배치) ----------------
 *
 * 셀 그리드를 따르는 TUI 와 달리, 썸네일·자유 배치 텍스트 등 GUI 영역
 * 에서 쓰는 픽셀 좌표 출력.  스냅샷 UI 의 GUI 영역 + 향후 스크린샷 갤러리
 * UI 가 공유한다. */

/* 픽셀 좌표 문자열 — ui_draw_string 과 동일 UTF-8 → CP437 변환 + 9×16
 * 글리프 사용, 단 시작 위치 (px, py) 가 자유.  각 글리프는 UI_CELL_W 폭
 * (9 px) 만큼 advance.  cell 정렬이 필요 없는 라벨·메타 텍스트용. */
void ui_draw_string_px(surface_t *s,
                       UINT32 px, UINT32 py,
                       const char *str, UINT32 fg, UINT32 bg);

/* 직접 blit (스케일·letterbox 없음).  src 는 packed UINT32 (0x00RRGGBB)
 * row-major, 행 stride = src_w.  surface 경계에 클립. */
void ui_draw_image(surface_t *s,
                   UINT32 dst_x, UINT32 dst_y,
                   const UINT32 *src, UINT32 src_w, UINT32 src_h);

/* Letterbox fit — src 의 aspect 보존하면서 (dst_w × dst_h) 안에 최대 fit.
 * 남는 letterbox 영역은 bg_color 로 채움.  Nearest-neighbor 스케일링.
 * src=NULL 이거나 src_w/src_h=0 이면 dst 영역 전체 bg_color 만 칠함. */
void ui_draw_image_letterbox(surface_t *s,
                             UINT32 dst_x, UINT32 dst_y,
                             UINT32 dst_w, UINT32 dst_h,
                             const UINT32 *src,
                             UINT32 src_w, UINT32 src_h,
                             UINT32 bg_color);

/* 1:1 viewport blit — src 의 (roi_x, roi_y, roi_w, roi_h) 영역을 dst
 * (dst_x, dst_y) 부터 직접 blit.  스케일 없음.  ROI 가 src 경계를 넘으면
 * 잘라냄.  surface 경계에도 클립.  스크린샷 갤러리의 1:1 풀스크린 뷰가
 * 사용.  ui_draw_image 와 같은 packed UINT32 (0x00RRGGBB) row-major
 * 입력. */
void ui_draw_image_roi(surface_t *s,
                       UINT32 dst_x, UINT32 dst_y,
                       const UINT32 *src, UINT32 src_w, UINT32 src_h,
                       UINT32 roi_x, UINT32 roi_y,
                       UINT32 roi_w, UINT32 roi_h);

#endif /* UI_DRAW_H */
