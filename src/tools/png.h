#ifndef PNG_H
#define PNG_H

#include <efi.h>

/*
 * PNG encode/decode wrapper around lodepng.
 *
 * Memory model — output buffers and any png_arena_alloc() blocks live
 * in lodepng's static arena (third_party/lodepng_shim).  The arena
 * is freed all-at-once by png_release(); individual blocks cannot be
 * released.  Lifecycle:
 *
 *   png_release();                                 // ensure clean
 *   void *staging = png_arena_alloc(N);            // optional
 *   png_encode_rgb(...) / png_decode_rgb(...);     // output → arena
 *   ...consume the output (write to disk, blit)... // valid here
 *   png_release();                                 // invalidates all
 *
 * png_encode_rgb / png_decode_rgb do NOT auto-reset the arena on
 * entry — the caller may have pre-allocated arena memory (e.g. a
 * 24bpp staging buffer for png_encode_rgb's input).  Always call
 * png_release() before starting a fresh operation.
 *
 * Not reentrant — one operation at a time across the whole binary.
 * Capture and gallery decode never run concurrently (single host
 * task), so this is fine.
 */

typedef struct {
    const char *key;    /* ≤ 79 chars Latin-1, NUL-terminated */
    const char *value;  /* arbitrary length Latin-1, NUL-terminated */
} png_text_t;

/* Invoked once per tEXt chunk during decode.  `key` and `value` point
 * into the lodepng arena and remain valid until png_release(). */
typedef void (*png_text_cb_t)(void *ctx, const char *key, const char *value);

/*
 * Encode RGB888 packed pixels to PNG.  `texts` may be NULL with
 * ntexts=0.  On success the caller may use *out_buf / *out_len until
 * the next png_* call.  Numeric error codes from lodepng are folded
 * into EFI_OUT_OF_RESOURCES (most lodepng errors at our config are
 * allocation failures from arena exhaustion).
 */
EFI_STATUS png_encode_rgb(const void *rgb, UINT32 w, UINT32 h,
                          const png_text_t *texts, UINT32 ntexts,
                          void **out_buf, UINTN *out_len);

/*
 * Decode PNG bytes to RGB888 packed pixels.  Calls `cb` (if non-NULL)
 * once per tEXt chunk before returning.  Same lifetime contract as
 * png_encode_rgb above for *out_rgb and the cb arguments.
 */
EFI_STATUS png_decode_rgb(const void *png_bytes, UINTN len,
                          void **out_rgb, UINT32 *out_w, UINT32 *out_h,
                          png_text_cb_t cb, void *cb_ctx);

/* Same, to RGBA8888 (R,G,B,A bytes) — images drawn with their alpha (ui_gfx). */
EFI_STATUS png_decode_rgba(const void *png_bytes, UINTN len,
                           void **out_rgba, UINT32 *out_w, UINT32 *out_h);

/* Allocate `size` bytes from lodepng's arena.  Returned pointer is
 * valid until the next png_release().  Useful for transient input
 * staging (24bpp pack buffer for png_encode_rgb).  Returns NULL on
 * exhaustion. */
void *png_arena_alloc(UINTN size);

/* Release the arena.  Invalidates any buffer/text/staging pointer
 * previously returned.  Idempotent — calling without a prior alloc/
 * encode/decode is harmless. */
void png_release(void);

#endif /* PNG_H */
