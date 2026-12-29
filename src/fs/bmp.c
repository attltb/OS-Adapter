/*
 * fs/bmp.c — Minimal BMP V4/V5 reader.  See bmp.h.
 */

#include "fs/bmp.h"
#include "fs/meta.h"
#include "tools/serial.h"
#include "fs/volume.h"   /* fs_ref_host_path — bmp_load_ref */
#include <stdio.h>
#include <string.h>

/* Asset 파일 최대 크기 — 현재 자산 (logo 3KB / cert_mark 25KB) 충분히
 * 커버.  메타파티션 자산 추가 시 키워야 하면 여기만 손봄. */
#define BMP_MAX_FILE_BYTES   65536

static UINT8 g_bmp_buf[BMP_MAX_FILE_BYTES];

/* ---- Little-endian readers (BMP 는 LE 고정) ----------------------- */

static UINT16 le16(const UINT8 *p) { return (UINT16)(p[0] | (p[1] << 8)); }
static UINT32 le32(const UINT8 *p)
{
    return (UINT32)(p[0]
                  | ((UINT32)p[1] <<  8)
                  | ((UINT32)p[2] << 16)
                  | ((UINT32)p[3] << 24));
}

static EFI_STATUS bmp_parse(const char *meta_path, UINTN n,
                            UINT32 *pixel_buf, UINTN pixel_buf_cap_bytes,
                            UINT32 *out_width, UINT32 *out_height);

static EFI_STATUS load_host(const char *hp, UINT32 *pixel_buf, UINTN pixel_buf_cap_bytes,
                            UINT32 *out_width, UINT32 *out_height)
{
    FILE *f = fopen(hp, "rb");
    if (!f) return EFI_NOT_FOUND;
    UINTN n = fread(g_bmp_buf, 1, sizeof g_bmp_buf, f);
    fclose(f);
    return bmp_parse(hp, n, pixel_buf, pixel_buf_cap_bytes, out_width, out_height);
}

EFI_STATUS bmp_load_asset(const char *rel, UINT32 *pixel_buf, UINTN pixel_buf_cap_bytes,
                          UINT32 *out_width, UINT32 *out_height)
{
    const char *root = meta_asset_root();
    char hp[512];
    if (!root || snprintf(hp, sizeof hp, "%s%s", root, rel) >= (int)sizeof hp) return EFI_NOT_FOUND;
    return load_host(hp, pixel_buf, pixel_buf_cap_bytes, out_width, out_height);
}

/* A picked image (Boot ▶ POST Screen ▶ Settings): a volume ref — "meta:/…" is
 * read through the machine folder like the assets, any other volume through its
 * kernel mount (fs_ref_host_path). */
EFI_STATUS bmp_load_ref(const char *ref,
                        UINT32 *pixel_buf, UINTN pixel_buf_cap_bytes,
                        UINT32 *out_width, UINT32 *out_height)
{
    if (!ref || !ref[0]) return EFI_NOT_FOUND;
    if (!strncmp(ref, "meta:", 5))
        return bmp_load(ref + 5, pixel_buf, pixel_buf_cap_bytes, out_width, out_height);
    char hp[512];
    if (EFI_ERROR(fs_ref_host_path(ref, hp, sizeof hp))) return EFI_NOT_FOUND;
    return load_host(hp, pixel_buf, pixel_buf_cap_bytes, out_width, out_height);
}

EFI_STATUS bmp_load(const char *meta_path,
                    UINT32 *pixel_buf, UINTN pixel_buf_cap_bytes,
                    UINT32 *out_width, UINT32 *out_height)
{
    if (!meta_path || !pixel_buf || !out_width || !out_height)
        return EFI_INVALID_PARAMETER;

    UINTN n = 0;
    EFI_STATUS st = meta_read_file(meta_path, g_bmp_buf,
                                   sizeof(g_bmp_buf), &n);
    if (EFI_ERROR(st)) {
        /* 누락 (NOT_FOUND) 은 정상 — 호출자가 silent skip. 다른 에러는
         * serial 로 흔적만 남기고 동일하게 silent skip 처리. */
        if (st != EFI_NOT_FOUND)
            serial_printf("[bmp] %s: meta_read_file failed (0x%lx)\n",
                          meta_path, (UINT64)st);
        return st;
    }
    return bmp_parse(meta_path, n, pixel_buf, pixel_buf_cap_bytes, out_width, out_height);
}

static EFI_STATUS bmp_parse(const char *meta_path, UINTN n,
                            UINT32 *pixel_buf, UINTN pixel_buf_cap_bytes,
                            UINT32 *out_width, UINT32 *out_height)
{
    if (n < 14 + 40) {                            /* BITMAPFILEHEADER + min DIB */
        serial_printf("[bmp] %s: too small (%lu bytes)\n",
                      meta_path, (UINT64)n);
        return EFI_UNSUPPORTED;
    }

    /* ---- BITMAPFILEHEADER (14 B) -------------------------------- */
    if (g_bmp_buf[0] != 'B' || g_bmp_buf[1] != 'M') {
        serial_printf("[bmp] %s: bad signature\n", meta_path);
        return EFI_UNSUPPORTED;
    }
    UINT32 px_offset = le32(g_bmp_buf + 10);

    /* ---- DIB header (size determines version) ------------------- */
    UINT32 dib_size = le32(g_bmp_buf + 14);
    /* 40 = BITMAPINFOHEADER, 108 = V4, 124 = V5.  V2/V3 (52/56) 도
     * 32bpp BGRA 의미는 동일하니 받아들임.  더 작으면 거부. */
    if (dib_size < 40) {
        serial_printf("[bmp] %s: dib_size %u too small\n",
                      meta_path, dib_size);
        return EFI_UNSUPPORTED;
    }
    if (n < 14 + dib_size) {
        serial_printf("[bmp] %s: file truncated\n", meta_path);
        return EFI_UNSUPPORTED;
    }

    /* width: signed INT32 BMP spec, 음수 의미 없으니 받지 않음.
     * height: 양수 = bottom-up, 음수 = top-down. 둘 다 처리. */
    INT32  w_s   = (INT32)le32(g_bmp_buf + 18);
    INT32  h_s   = (INT32)le32(g_bmp_buf + 22);
    UINT16 planes = le16(g_bmp_buf + 26);
    UINT16 bpp   = le16(g_bmp_buf + 28);
    UINT32 compr = le32(g_bmp_buf + 30);

    if (w_s <= 0 || h_s == 0 || planes != 1 || (bpp != 32 && bpp != 24)) {
        serial_printf("[bmp] %s: unsupported (%dx%d planes=%u bpp=%u)\n",
                      meta_path, (INT64)w_s, (INT64)h_s, planes, bpp);
        return EFI_UNSUPPORTED;
    }
    /* BI_RGB (0) + BI_BITFIELDS (3) 만 OK.  BI_BITFIELDS 의 channel mask
     * 가 비표준 (e.g. ABGR) 일 수 있지만 우리 자산은 BGRA 만 — 마스크
     * 검사는 생략하고 BGRA 가정으로 진행. */
    if (compr != 0 && !(compr == 3 && bpp == 32)) {
        serial_printf("[bmp] %s: compressed (compr=%u)\n",
                      meta_path, compr);
        return EFI_UNSUPPORTED;
    }

    UINT32 w   = (UINT32)w_s;
    BOOLEAN top_down = (h_s < 0);
    UINT32 h   = top_down ? (UINT32)(-h_s) : (UINT32)h_s;

    /* 픽셀 row stride: 4-byte 정렬 — 32bpp 는 w * 4 정확, 24bpp (그림판 등이
     * 저장하는 보통 BMP) 는 채움 바이트가 붙는다. */
    const UINT32 px_bytes = bpp / 8u;
    UINTN row_bytes  = ((UINTN)w * px_bytes + 3) & ~(UINTN)3;
    UINTN need_bytes = row_bytes * h;
    if (pixel_buf_cap_bytes < (UINTN)w * 4 * h) {
        serial_printf("[bmp] %s: caller buf too small (%lu < %lu)\n",
                      meta_path, (UINT64)pixel_buf_cap_bytes,
                      (UINT64)w * 4 * h);
        return EFI_BUFFER_TOO_SMALL;
    }
    if (px_offset > n || px_offset + need_bytes > n) {
        serial_printf("[bmp] %s: pixel data out of file\n", meta_path);
        return EFI_UNSUPPORTED;
    }

    /* ---- 픽셀 디코드: BGR(A) → 0x00RRGGBB top-down ---------------- */
    const UINT8 *src_base = g_bmp_buf + px_offset;
    for (UINT32 y = 0; y < h; y++) {
        UINT32 src_row = top_down ? y : (h - 1 - y);
        const UINT8 *src = src_base + (UINTN)src_row * row_bytes;
        UINT32 *dst      = pixel_buf + (UINTN)y * w;
        for (UINT32 x = 0; x < w; x++) {
            UINT32 b = src[0];
            UINT32 g = src[1];
            UINT32 r = src[2];
            /* alpha (src[3]) 는 무시 — opaque 자산 약속. */
            dst[x] = (r << 16) | (g << 8) | b;
            src += px_bytes;
        }
    }

    *out_width  = w;
    *out_height = h;
    serial_printf("[bmp] %s: %ux%u loaded\n", meta_path, w, h);
    return EFI_SUCCESS;
}
