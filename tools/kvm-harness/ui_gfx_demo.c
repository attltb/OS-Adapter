/*
 * ui_gfx_demo.c — render a vesamenu-style screen with ui_gfx into a PNG, no VMM.
 *
 *   build/ui-gfx-demo OUT.png [W H SCALE [BACKGROUND.png]]
 *
 * Proves the drawing materials (blend · frame · shadowed text · images) at a real
 * screen size.  Without a background PNG it paints a placeholder (gradient + a
 * translucent shape) — the real wallpaper is a design asset.
 */
#include "ui/ui_gfx.h"
#include "tools/png.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void placeholder_bg(surface_t *s)
{
    ui_gfx_vgradient(s, 0, 0, (INT32)s->w, (INT32)s->h, 0x10243Cu, 0x04080Eu);
    /* a big slanted band — stands in for the wallpaper's artwork */
    for (UINT32 y = 0; y < s->h; y++) {
        INT32 x0 = (INT32)(s->w * 55 / 100) + (INT32)y / 2 - (INT32)(s->h / 4);
        ui_gfx_blend_rect(s, x0, (INT32)y, (INT32)(s->w / 5), 1, 0xE07A1Fu, 200);
    }
}

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: %s OUT.png [W H SCALE [BG.png]]\n", argv[0]); return 1; }
    UINT32 W = argc > 3 ? (UINT32)atoi(argv[2]) : 800, H = argc > 3 ? (UINT32)atoi(argv[3]) : 600;
    UINT32 k = argc > 4 ? (UINT32)atoi(argv[4]) : 1;
    surface_t s = { .pixels = calloc((size_t)W * H, 4), .w = W, .h = H, .stride = W };

    ui_image_t bg = {0}, bgs = {0};
    if (argc > 5 && !EFI_ERROR(ui_image_load_png(argv[5], &bg))
        && !EFI_ERROR(ui_image_resample_cover(&bg, W, H, &bgs)))
        ui_gfx_image(&s, 0, 0, &bgs, 255);
    else
        placeholder_bg(&s);

    const UINT32 ch = 16 * k, cw = 8 * k;               /* one text line / column */
    ui_text_style_t t  = { .fg = 0xE8E8E8u, .scale = k, .shadow = 0x000000u, .shadow_alpha = 200 };
    ui_text_style_t ti = t;  ti.fg = 0x7FC8FFu;          /* title */
    ui_text_style_t td = t;  td.fg = 0x9AA4AEu;          /* dim */
    ui_text_style_t th = t;  th.fg = 0xFFD75Eu;          /* hint */

    /* Menu box: 60 columns wide, centred, a third down. */
    INT32 bw = (INT32)(cw * 62), bx = ((INT32)W - bw) / 2, by = (INT32)(H / 10);
    static const char *items[] = {
        "Windows 98 SE              Pentium II Class",
        "MS-DOS 6.22 Games          Pentium II Class",
        "Windows 95 OSR2            Pentium II Class   (hidden)",
        "",
        "New Machine…",
        "Install Folder & Boot Menu",
        "Power Off",
    };
    const int n = (int)(sizeof items / sizeof items[0]), sel = 0;
    INT32 bh = (INT32)(ch * (n + 4));
    ui_gfx_blend_rect(&s, bx, by, bw, bh, 0x000000u, 110);             /* see-through body */
    ui_gfx_frame(&s, bx, by, bw, bh, k, 0xC8D0D8u, 220);               /* thin border */
    const char *title = "OS Adapter Manager";
    ui_gfx_text(&s, bx + (bw - (INT32)ui_gfx_text_width(title, k)) / 2, by + (INT32)ch / 2, title, &ti);
    ui_gfx_blend_rect(&s, bx + (INT32)cw, by + (INT32)(ch * 2) - (INT32)(ch / 4), bw - 2 * (INT32)cw, (INT32)k,
                      0xC8D0D8u, 120);                                 /* rule under title */
    for (int i = 0; i < n; i++) {
        INT32 y = by + (INT32)(ch * (2 + i)) + (INT32)(ch / 4);
        if (!items[i][0]) continue;
        if (i == sel) {
            ui_gfx_blend_rect(&s, bx + (INT32)(cw / 2), y - (INT32)k, bw - (INT32)cw, (INT32)(ch + 2 * k), 0xFFFFFFu, 60);
            ui_gfx_frame(&s, bx + (INT32)(cw / 2), y - (INT32)k, bw - (INT32)cw, (INT32)(ch + 2 * k), k, 0xFFFFFFu, 140);
        }
        ui_gfx_text(&s, bx + (INT32)(cw * 2), y, items[i], i == 2 ? &td : &t);
        if (i < 3) ui_gfx_text(&s, bx + bw - (INT32)(cw * 3), y, ">", &t);
    }
    const char *hint = "Enter = Start    → = Machine Menu    Del = Remove";
    ui_gfx_text(&s, ((INT32)W - (INT32)ui_gfx_text_width(hint, k)) / 2, by + bh + (INT32)ch, hint, &th);

    INT32 fy = (INT32)H - (INT32)(ch * 5);
    ui_gfx_text(&s, (INT32)(cw * 3), fy,                  "* OS Adapter 0.7 — 3 machines in /OS Adapter (NTFS, Data)", &t);
    ui_gfx_text(&s, (INT32)(cw * 3), fy + (INT32)ch,      "* 한글 표시 시험: 게스트 머신 관리자", &t);
    ui_gfx_text(&s, (INT32)(cw * 3), fy + 2 * (INT32)ch,  "* Booted from GRUB entry \"OS Adapter Manager\"", &td);

    /* Encode. */
    UINT8 *rgb = malloc((size_t)W * H * 3);
    for (UINTN i = 0; i < (UINTN)W * H; i++) {
        rgb[i * 3] = (UINT8)(s.pixels[i] >> 16); rgb[i * 3 + 1] = (UINT8)(s.pixels[i] >> 8); rgb[i * 3 + 2] = (UINT8)s.pixels[i];
    }
    void *out = NULL; UINTN len = 0;
    png_release();
    if (EFI_ERROR(png_encode_rgb(rgb, W, H, NULL, 0, &out, &len))) { fprintf(stderr, "encode failed\n"); return 1; }
    FILE *f = fopen(argv[1], "wb");
    if (!f || fwrite(out, 1, len, f) != len) { perror(argv[1]); return 1; }
    fclose(f);
    printf("%s: %ux%u scale %u\n", argv[1], W, H, k);
    ui_image_free(&bg); ui_image_free(&bgs);
    return 0;
}
