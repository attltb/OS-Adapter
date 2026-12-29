/*
 * png.c — thin wrapper around lodepng for the Screenshot feature.
 * See png.h for the API contract and lifetime rules.
 */

#include "png.h"
#include "lodepng.h"
#include "lodepng_shim.h"

EFI_STATUS png_encode_rgb(const void *rgb, UINT32 w, UINT32 h,
                          const png_text_t *texts, UINT32 ntexts,
                          void **out_buf, UINTN *out_len)
{
    if (!rgb || !out_buf || !out_len || w == 0 || h == 0) {
        return EFI_INVALID_PARAMETER;
    }

    /* No defensive arena reset — caller's staging buffer (passed via
     * `rgb`) may live in the arena and would be wiped.  Caller must
     * have called png_release() before any png_arena_alloc() that
     * produced `rgb`. */

    LodePNGState state;
    lodepng_state_init(&state);
    state.info_raw.colortype       = LCT_RGB;
    state.info_raw.bitdepth        = 8;
    state.info_png.color.colortype = LCT_RGB;
    state.info_png.color.bitdepth  = 8;

    for (UINT32 i = 0; i < ntexts; i++) {
        if (lodepng_add_text(&state.info_png, texts[i].key, texts[i].value)) {
            lodepng_arena_reset();
            return EFI_OUT_OF_RESOURCES;
        }
    }

    unsigned char *bytes = NULL;
    size_t bytes_len = 0;
    unsigned err = lodepng_encode(&bytes, &bytes_len, rgb, w, h, &state);
    if (err) {
        lodepng_arena_reset();
        return EFI_OUT_OF_RESOURCES;
    }

    *out_buf = bytes;
    *out_len = bytes_len;
    return EFI_SUCCESS;
}

static EFI_STATUS png_decode_as(const void *png_bytes, UINTN len, LodePNGColorType ct,
                                void **out_rgb, UINT32 *out_w, UINT32 *out_h,
                                png_text_cb_t cb, void *cb_ctx)
{
    if (!png_bytes || !out_rgb || !out_w || !out_h || len == 0) {
        return EFI_INVALID_PARAMETER;
    }

    /* No defensive arena reset — see encode comment.  Caller manages
     * via png_release(). */

    LodePNGState state;
    lodepng_state_init(&state);
    state.info_raw.colortype     = ct;
    state.info_raw.bitdepth      = 8;
    /* read_text_chunks default is 1, but spell it out — without this
     * the tEXt callbacks would silently get nothing back. */
    state.decoder.read_text_chunks = 1;

    unsigned char *pixels = NULL;
    unsigned dw = 0, dh = 0;
    unsigned err = lodepng_decode(&pixels, &dw, &dh, &state,
                                  png_bytes, (size_t)len);
    if (err) {
        lodepng_arena_reset();
        return EFI_OUT_OF_RESOURCES;
    }

    if (cb) {
        for (size_t i = 0; i < state.info_png.text_num; i++) {
            cb(cb_ctx,
               state.info_png.text_keys[i],
               state.info_png.text_strings[i]);
        }
    }

    *out_rgb = pixels;
    *out_w   = dw;
    *out_h   = dh;
    return EFI_SUCCESS;
}

void *png_arena_alloc(UINTN size)
{
    return lodepng_malloc((size_t)size);
}

void png_release(void)
{
    lodepng_arena_reset();
}

EFI_STATUS png_decode_rgb(const void *png_bytes, UINTN len,
                          void **out_rgb, UINT32 *out_w, UINT32 *out_h,
                          png_text_cb_t cb, void *cb_ctx)
{
    return png_decode_as(png_bytes, len, LCT_RGB, out_rgb, out_w, out_h, cb, cb_ctx);
}

EFI_STATUS png_decode_rgba(const void *png_bytes, UINTN len,
                           void **out_rgba, UINT32 *out_w, UINT32 *out_h)
{
    return png_decode_as(png_bytes, len, LCT_RGBA, out_rgba, out_w, out_h, NULL, NULL);
}
