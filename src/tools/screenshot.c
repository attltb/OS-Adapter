/*
 * screenshot.c — capture the active surface to PNG on the metadata
 * partition.  See docs/host/DESIGN-SCREENSHOT.md for the design freeze and
 * screenshot.h for the public contract.
 *
 * Flow: pick source surface (guest vs hypervisor) from ui_mode →
 * pack used_rect into 24bpp staging (in the lodepng arena) → build
 * tEXt metadata → lodepng encode → meta_write_file →
 * release arena.
 */

#include <efi.h>
#include <efilib.h>

#include "screenshot.h"
#include "png.h"
#include <time.h>
#include "ui/ui.h"
#include "render/render_ctx.h"
#include "render/surface.h"
#include "fs/meta.h"

/* ================================================================== */
/* Source surface selection                                            */
/* ================================================================== */

/*
 * Map current ui_mode to the surface whose used_rect we will capture.
 * Design rule: Layer 1 menu must NOT appear in capture — when triggered
 * from ACTIVE, source is guest_surface (the menu lives on
 * hypervisor_surface and is composited only at present time), so we
 * naturally skip it.  Layer 2/3 fullscreen apps and BOOT POST screen
 * render to hypervisor_surface, so we capture that.
 *
 * §shot-pub — the guest case returns NULL: the caller reads the PUBLISHED
 * guest frame (guest_present_peek), not guest_surface.  Since 3afc6425 the
 * screen shows only published frames and guest_surface is the slot the
 * render worker is drawing the NEXT frame into — capturing it saved
 * half-drawn frames (Win95 DH4PK V2-SLI 11-08: top rows black, bottom drawn).
 */
static surface_t *capture_source(void)
{
    switch (ui_mode()) {
    case UI_MODE_BOOT:
    case UI_MODE_SETUP:
    case UI_MODE_SNAPSHOT:
    case UI_MODE_HOSTLOG:
    case UI_MODE_EXEC:
    case UI_MODE_MACROAPP:
    case UI_MODE_MEMVIEW:
    case UI_MODE_SCREENSHOT:
    case UI_MODE_USBDISKS:
        return &hypervisor_surface;
    case UI_MODE_RUNNING:
    case UI_MODE_ACTIVE:
    case UI_MODE_PAUSED_NO_UI:
    default:
        return NULL;   /* §shot-pub — published guest frame */
    }
}

/* ================================================================== */
/* Path builder + filename search                                      */
/* ================================================================== */

/* Writes "/SCREENSHOT/SHOTnnn.PNG" into out (>= 24 bytes).  idx ≤ 999.
 * Forward-slash, leading-slash form: meta_path() (src/fs/meta.c) rejects any
 * path that does not start with '/' and does not translate backslashes, so the
 * gallery reader / snapshot / hostlog convention ("/DIR/FILE") is mandatory. */
static void path_for(char *out, UINT32 idx)
{
    const char *prefix = "/SCREENSHOT/SHOT";
    UINTN i = 0;
    while (prefix[i]) { out[i] = prefix[i]; i++; }
    out[i++] = (char)('0' + (idx / 100) % 10);
    out[i++] = (char)('0' + (idx / 10)  % 10);
    out[i++] = (char)('0' +  idx        % 10);
    out[i++] = '.';
    out[i++] = 'P';
    out[i++] = 'N';
    out[i++] = 'G';
    out[i]   = 0;
}

/*
 * Smallest missing index in [0, 999].  Galloping probe + binary search
 * on meta_file_exists, ~20 stat calls worst case.  Returns
 * EFI_VOLUME_FULL when SHOT999 exists (1000-file ceiling).
 *
 * "Smallest missing" semantics instead of strict "max+1": deleted gaps
 * get reused.  This trades monotonic numbering for never running out
 * before truly hitting 1000 files.
 */
static EFI_STATUS find_next_index(UINT32 *out_idx)
{
    char path[SCREENSHOT_PATH_MAX];

    path_for(path, 0);
    if (!meta_file_exists(path)) { *out_idx = 0; return EFI_SUCCESS; }

    /* All slots taken? */
    path_for(path, 999);
    if (meta_file_exists(path)) return EFI_VOLUME_FULL;

    /* Galloping: keep doubling hi until missing. */
    UINT32 lo = 0;        /* exists */
    UINT32 hi = 1;
    while (hi < 1000) {
        path_for(path, hi);
        if (!meta_file_exists(path)) break;
        lo = hi;
        hi *= 2;
    }
    if (hi > 999) hi = 999;   /* guard: already verified 999 missing */

    /* Binary search smallest missing in (lo, hi]. */
    while (lo + 1 < hi) {
        UINT32 mid = lo + (hi - lo) / 2;
        path_for(path, mid);
        if (meta_file_exists(path)) lo = mid;
        else hi = mid;
    }
    *out_idx = hi;
    return EFI_SUCCESS;
}

/* ================================================================== */
/* 32bpp → 24bpp pack                                                  */
/* ================================================================== */

/* surface->pixels[y*stride + x] is 0x00RRGGBB.  Pack RGB byte-order
 * into out[y*w*3 + x*3 .. +3] for lodepng LCT_RGB input. */
static void pack32_to_24(UINT8 *out,
                         const UINT32 *src, UINT32 src_x, UINT32 src_y,
                         UINT32 src_stride,
                         UINT32 w, UINT32 h)
{
    for (UINT32 y = 0; y < h; y++) {
        const UINT32 *in_row =
            src + (UINTN)(src_y + y) * src_stride + src_x;
        UINT8 *out_row = out + (UINTN)y * w * 3;
        for (UINT32 x = 0; x < w; x++) {
            UINT32 px = in_row[x] & 0x00FFFFFFu;
            out_row[x*3 + 0] = (UINT8)((px >> 16) & 0xFF);
            out_row[x*3 + 1] = (UINT8)((px >> 8)  & 0xFF);
            out_row[x*3 + 2] = (UINT8)( px        & 0xFF);
        }
    }
}

/* ================================================================== */
/* Metadata helpers                                                    */
/* ================================================================== */

static void put_digits(char *buf, UINTN cap, UINTN *i, UINT32 v)
{
    /* Up to 5 digits (we only format dimensions ≤ ~10000 and 2-digit
     * date/time fields). */
    char tmp[6];
    UINT32 n = 0;
    if (v == 0) tmp[n++] = '0';
    while (v && n < sizeof(tmp)) { tmp[n++] = (char)('0' + v % 10); v /= 10; }
    while (n-- > 0 && *i + 1 < cap) buf[(*i)++] = tmp[n];
}

static void format_dim(char *buf, UINTN cap, UINT32 w, UINT32 h)
{
    UINTN i = 0;
    put_digits(buf, cap, &i, w);
    if (i + 1 < cap) buf[i++] = 'x';
    put_digits(buf, cap, &i, h);
    if (i < cap) buf[i] = 0; else buf[cap - 1] = 0;
}

static void put_2digit(char *buf, UINTN cap, UINTN *i, UINT32 v)
{
    if (*i + 1 < cap) buf[(*i)++] = (char)('0' + (v / 10) % 10);
    if (*i + 1 < cap) buf[(*i)++] = (char)('0' +  v       % 10);
}

/* "YYYY-MM-DD HH:MM:SS" from the host clock (local time).  Buf empty on
 * failure. */
static void format_capture_time(char *buf, UINTN cap)
{
    if (cap < 1) return;
    buf[0] = 0;
    time_t now = time(NULL);
    struct tm tmv;
    if (!localtime_r(&now, &tmv)) return;

    UINTN i = 0;
    UINT32 y = (UINT32)(tmv.tm_year + 1900);
    if (i + 4 < cap) {
        buf[i++] = (char)('0' + (y / 1000) % 10);
        buf[i++] = (char)('0' + (y / 100)  % 10);
        buf[i++] = (char)('0' + (y / 10)   % 10);
        buf[i++] = (char)('0' +  y         % 10);
    }
    if (i + 1 < cap) buf[i++] = '-';
    put_2digit(buf, cap, &i, (UINT32)(tmv.tm_mon + 1));
    if (i + 1 < cap) buf[i++] = '-';
    put_2digit(buf, cap, &i, (UINT32)tmv.tm_mday);
    if (i + 1 < cap) buf[i++] = ' ';
    put_2digit(buf, cap, &i, (UINT32)tmv.tm_hour);
    if (i + 1 < cap) buf[i++] = ':';
    put_2digit(buf, cap, &i, (UINT32)tmv.tm_min);
    if (i + 1 < cap) buf[i++] = ':';
    put_2digit(buf, cap, &i, (UINT32)tmv.tm_sec);
    if (i < cap) buf[i] = 0; else buf[cap - 1] = 0;
}

/* FNV-1a 32-bit hash of __DATE__ " " __TIME__ — same recipe snapshot
 * uses for build_hash, just kept local so we don't widen its API.
 * Each build gets a distinct value. */
static UINT32 compute_build_hash(void)
{
    const char *s = __DATE__ " " __TIME__;
    UINT32 h = 0x811C9DC5u;
    while (*s) {
        h ^= (UINT8)*s++;
        h *= 0x01000193u;
    }
    return h;
}

static void format_build_hash(char *buf, UINTN cap)
{
    if (cap < 1) return;
    UINT32 h = compute_build_hash();
    static const char hex[] = "0123456789abcdef";
    UINTN i = 0;
    if (i + 2 < cap) { buf[i++] = '0'; buf[i++] = 'x'; }
    for (INT32 shift = 28; shift >= 0 && i + 1 < cap; shift -= 4) {
        buf[i++] = hex[(h >> shift) & 0xF];
    }
    if (i < cap) buf[i] = 0; else buf[cap - 1] = 0;
}

/* ================================================================== */
/* Public entry                                                        */
/* ================================================================== */

EFI_STATUS screenshot_capture(char *out_path, UINTN out_cap)
{
    if (out_path && out_cap > 0) out_path[0] = 0;

    if (!meta_is_mounted()) return EFI_NOT_READY;

    /* Idempotent — mkdir on existing dir returns OK. */
    meta_mkdir("/SCREENSHOT");

    surface_t *src = capture_source();

    UINT32 idx = 0;
    EFI_STATUS st = find_next_index(&idx);
    if (EFI_ERROR(st)) return st;

    char path[SCREENSHOT_PATH_MAX];
    path_for(path, idx);

    /* §shot-pub — the published slot is copied without pinning it: the pin
     * (guest_read_slot) is the presenter's alone, and a second holder would
     * clobber it.  Instead, the publisher only ever writes a slot that is NOT
     * the published one (guest_present_rotate · copy-mode `back`), so a copy
     * is whole when the published seq is the same before and after it.  On a
     * change, copy again from the new frame. */
    UINT32 w = 0, h = 0;
    UINT8 *staging = NULL;
    for (int tries = 0; ; tries++) {
        surface_t pub;
        UINT32 seq0 = 0, seq1 = 0;
        if (!src) pub = guest_present_peek(&seq0);
        const surface_t *s = src ? src : &pub;
        w = s->used.w;
        h = s->used.h;
        if (w == 0 || h == 0 || !s->pixels) return EFI_INVALID_PARAMETER;

        /* Fresh arena — staging + encoder output go into it. */
        png_release();
        staging = (UINT8 *)png_arena_alloc((UINTN)w * h * 3);
        if (!staging) { png_release(); return EFI_OUT_OF_RESOURCES; }

        pack32_to_24(staging, s->pixels, s->used.x, s->used.y,
                     s->stride, w, h);

        if (src) break;
        (void)guest_present_peek(&seq1);
        if (seq1 == seq0 || tries >= 7) break;   /* 7 = 발행자 폭주 — 최신본 */
    }

    /* Metadata.  All keys are short Latin-1 (well under PNG's 79-char
     * tEXt keyword limit); values likewise short. */
    char dim_buf[24], time_buf[24], hash_buf[12];
    format_dim       (dim_buf,  sizeof(dim_buf),  w, h);
    format_capture_time(time_buf, sizeof(time_buf));
    format_build_hash(hash_buf, sizeof(hash_buf));

    png_text_t texts[3];
    UINT32 ntexts = 0;
    texts[ntexts].key   = "Dimensions";
    texts[ntexts].value = dim_buf;
    ntexts++;
    if (time_buf[0]) {
        texts[ntexts].key   = "CapturedAt";
        texts[ntexts].value = time_buf;
        ntexts++;
    }
    texts[ntexts].key   = "BuildHash";
    texts[ntexts].value = hash_buf;
    ntexts++;

    void *png_buf = NULL;
    UINTN png_len = 0;
    st = png_encode_rgb(staging, w, h, texts, ntexts, &png_buf, &png_len);
    if (EFI_ERROR(st)) { png_release(); return st; }

    st = meta_write_file(path, png_buf, png_len);
    png_release();

    if (EFI_ERROR(st)) {
        /* "부분 파일 잔존 금지" — meta_write_file may have left a
         * truncated SHOT###.PNG on ENOSPC.  Delete defensively. */
        if (meta_file_exists(path)) meta_unlink(path);
        return EFI_DEVICE_ERROR;
    }

    if (out_path && out_cap > 0) {
        UINTN i = 0;
        while (path[i] && i + 1 < out_cap) { out_path[i] = path[i]; i++; }
        out_path[i] = 0;
    }
    return EFI_SUCCESS;
}
