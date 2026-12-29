/*
 * vga_fonts.h — VGA BIOS font data declarations
 *
 * Three standard VGA font sizes: 8x8, 8x14, 8x16.
 * Used by the VGA BIOS ROM image and INT 10h font handlers.
 */

#ifndef VGA_FONTS_H
#define VGA_FONTS_H

#include <efi.h>

extern const UINT8 vgafont8[256 * 8];
extern const UINT8 vgafont14[256 * 14];
extern const UINT8 vgafont16[256 * 16];

#endif /* VGA_FONTS_H */
