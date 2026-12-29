#ifndef FS_BMP_H
#define FS_BMP_H

#include <efi.h>

/*
 * fs/bmp.h — Minimal BMP V4/V5 reader for vintage POST screen assets.
 *
 * Scope: 24bpp BGR (what Paint and most editors save) or 32bpp BGRA, no
 * compression (BI_RGB) or, 32bpp, BI_BITFIELDS with standard BGRA channel masks.  BITMAPINFOHEADER (40 B) /
 * BITMAPV4HEADER (108 B) / BITMAPV5HEADER (124 B) all accepted.
 * Asset designer pipeline (typical "Save as BMP — 32bpp" in image
 * editors) produces V5 with BGRA, which is what we target.
 *
 * Source = metadata FAT partition (meta_read_file path).
 *
 * Out pixel format: 0x00RRGGBB rows top-down, matching surface_t.
 * Caller provides the pixel buffer; size is known from the asset's
 * fixed dimensions (e.g. logo = 35x22 → 35*22*4 = 3080 bytes).
 *
 * Errors are non-fatal — design line 245 says missing/malformed
 * assets silent-skip.  Callers ignore the error code and just
 * leave the slot blank.
 */

/* Same, from a shared asset of the install («/ASSETS/LOGO.BMP» under meta_asset_root). */
EFI_STATUS bmp_load_asset(const char *rel, UINT32 *pixel_buf, UINTN pixel_buf_cap_bytes,
                          UINT32 *out_width, UINT32 *out_height);

/* Same, from a volume reference (a Picker result). */
EFI_STATUS bmp_load_ref(const char *ref, UINT32 *pixel_buf, UINTN pixel_buf_cap_bytes,
                        UINT32 *out_width, UINT32 *out_height);

EFI_STATUS bmp_load(const char *meta_path,
                    UINT32 *pixel_buf, UINTN pixel_buf_cap_bytes,
                    UINT32 *out_width, UINT32 *out_height);

#endif /* FS_BMP_H */
