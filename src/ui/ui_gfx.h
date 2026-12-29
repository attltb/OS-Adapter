#ifndef UI_GFX_H
#define UI_GFX_H

#include "render/surface.h"

/*
 * ui_gfx.h — free-pixel drawing for the screens that do not wear the BIOS look
 * (OS Adapter Manager first; later the per-machine-class Setup skins).
 *
 * ui_draw is the 80×25 grid: 9×16 cells, CGA colours, every glyph paints its
 * background.  This layer is what a SYSLINUX-vesamenu-style screen is made of:
 *
 *   - alpha blending      (a translucent selection bar · a box the background shows through)
 *   - outlines            (thin frames, any thickness)
 *   - text without a background, with a drop shadow, at an integer scale
 *                         (same VGA font / Unifont as ui_draw — 8 px advance, 16 for wide)
 *   - images              (PNG with alpha · resampled once to cover a screen)
 *
 * Works on any surface size; coordinates are signed and everything clips, so a
 * shadow or an image may hang over an edge.  Colours are 0x00RRGGBB, alpha
 * 0..255 (255 = opaque).  Writes never leave a sentinel high byte (surface.h).
 * Dirty marking is the caller's, as with ui_draw.
 */

#define UI_GFX_GLYPH_W 8      /* advance of a half-width glyph at scale 1 */
#define UI_GFX_GLYPH_H 16

/* ---- fills ---------------------------------------------------------- */

/* rgb over (x, y, w, h) at alpha (255 = plain fill). */
void ui_gfx_blend_rect(surface_t *s, INT32 x, INT32 y, INT32 w, INT32 h,
                       UINT32 rgb, UINT32 alpha);

/* Outline of (x, y, w, h), `t` px thick, drawn inside the rect. */
void ui_gfx_frame(surface_t *s, INT32 x, INT32 y, INT32 w, INT32 h, UINT32 t,
                  UINT32 rgb, UINT32 alpha);

/* Vertical gradient top → bottom (opaque). */
void ui_gfx_vgradient(surface_t *s, INT32 x, INT32 y, INT32 w, INT32 h,
                      UINT32 top, UINT32 bottom);

/* ---- text ------------------------------------------------------------ */

typedef struct {
    UINT32 fg;
    UINT32 alpha;          /* of fg; 0 = 255 (opaque) */
    UINT32 scale;          /* integer pixel scale; 0 = 1 */
    UINT32 shadow;         /* drop-shadow colour */
    UINT32 shadow_alpha;   /* 0 = no shadow */
    INT32  shadow_dx;      /* offset in glyph pixels (× scale); 0,0 = 1,1 */
    INT32  shadow_dy;
} ui_text_style_t;

/* UTF-8 text at pixel (x, y) — its top-left; no background.  Returns the width
 * drawn in px (the same as ui_gfx_text_width). */
UINT32 ui_gfx_text(surface_t *s, INT32 x, INT32 y, const char *str,
                   const ui_text_style_t *st);

/* Width in px of str at `scale` (half-width 8 · wide 16 · combining 0, × scale). */
UINT32 ui_gfx_text_width(const char *str, UINT32 scale);

/* ---- images ---------------------------------------------------------- */

typedef struct {
    UINT32 *px;            /* 0xAARRGGBB rows, stride = w; A 255 = opaque */
    UINT32  w, h;
} ui_image_t;

/* A PNG file (host path) → *out (malloc'd; ui_image_free).  Alpha kept.
 * EFI_NOT_FOUND = no file; anything else = unreadable.  The caller skips
 * the image on error (the screen draws without it). */
EFI_STATUS ui_image_load_png(const char *host_path, ui_image_t *out);
void       ui_image_free(ui_image_t *im);

/* src resampled (bilinear) to exactly w × h, keeping its aspect by cropping the
 * overflow evenly ("cover" — a wallpaper on any screen shape).  Into *out
 * (malloc'd).  Do it once per screen size, not per frame. */
EFI_STATUS ui_image_resample_cover(const ui_image_t *src, UINT32 w, UINT32 h,
                                   ui_image_t *out);

/* src at (x, y) 1:1, composited by its own alpha × `alpha` (255 = as is). */
void ui_gfx_image(surface_t *s, INT32 x, INT32 y, const ui_image_t *src,
                  UINT32 alpha);

#endif /* UI_GFX_H */
