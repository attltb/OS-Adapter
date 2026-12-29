/*
 * Volume reference text parsing — see volume_ref.h.
 *
 * Resolution (ref → fs_volume_t* + path) lives in fs/volume.c so this
 * module stays free of FS backend knowledge.
 */

#include "volume_ref.h"
#include "tools/serial.h"

/* ================================================================== */
/* Local helpers                                                       */
/* ================================================================== */

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static BOOLEAN parse_hex_byte(const char *p, UINT8 *out)
{
    int hi = hex_val(p[0]);
    int lo = hex_val(p[1]);
    if (hi < 0 || lo < 0) return FALSE;
    *out = (UINT8)((hi << 4) | lo);
    return TRUE;
}

static BOOLEAN parse_hex32(const char *p, UINTN len, UINT32 *out)
{
    UINT32 v = 0;
    for (UINTN i = 0; i < len; i++) {
        int d = hex_val(p[i]);
        if (d < 0) return FALSE;
        v = (v << 4) | (UINT32)d;
    }
    *out = v;
    return TRUE;
}

/* Compare a run of chars to a literal prefix (case-sensitive). */
static BOOLEAN starts_with(const char *s, const char *prefix)
{
    while (*prefix) {
        if (*s != *prefix) return FALSE;
        s++; prefix++;
    }
    return TRUE;
}

/* Parse a GPT GUID in canonical text form
 *     XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX
 * into on-disk mixed-endian byte order (first 3 fields LE, last 2 BE).
 * Returns FALSE on malformed input. */
static BOOLEAN parse_guid(const char *p, UINT8 out[16])
{
    static const int group_len[5] = { 8, 4, 4, 4, 12 };
    static const BOOLEAN little_endian[5] = { TRUE, TRUE, TRUE, FALSE, FALSE };

    UINT8 buf[16];
    UINTN out_pos = 0;

    const char *q = p;
    for (int g = 0; g < 5; g++) {
        if (g > 0) {
            if (*q != '-') return FALSE;
            q++;
        }
        int nbytes = group_len[g] / 2;
        UINT8 tmp[8];
        for (int i = 0; i < nbytes; i++) {
            if (!parse_hex_byte(q, &tmp[i])) return FALSE;
            q += 2;
        }
        if (little_endian[g]) {
            for (int i = nbytes - 1; i >= 0; i--)
                buf[out_pos++] = tmp[i];
        } else {
            for (int i = 0; i < nbytes; i++)
                buf[out_pos++] = tmp[i];
        }
    }

    /* Input must end after last hex group.  Caller has already trimmed
     * any trailing ':', so *q should be either '\0' or we rely on the
     * caller's boundary check. */
    (void)out_pos;

    for (int i = 0; i < 16; i++) out[i] = buf[i];
    return TRUE;
}

/* ================================================================== */
/* Parser                                                              */
/* ================================================================== */

EFI_STATUS volume_ref_parse(char *s, volume_ref_t *out)
{
    if (!s || !out) return EFI_INVALID_PARAMETER;

    /* ---- meta:<path> ---- */
    if (starts_with(s, "meta:")) {
        out->type = VOLUME_REF_META;
        out->path = s + 5;
        if (*out->path != '/') {
            serial_printf("volume_ref: meta: path must be absolute ('/...')\n");
            return EFI_INVALID_PARAMETER;
        }
        return EFI_SUCCESS;
    }

    /* ---- pool:<path> — the shared disk pool (DESIGN-INSTALL-LAYOUT.md) ---- */
    if (starts_with(s, "pool:")) {
        out->type = VOLUME_REF_POOL;
        out->path = s + 5;
        if (*out->path != '/') {
            serial_printf("volume_ref: pool: path must be absolute ('/...')\n");
            return EFI_INVALID_PARAMETER;
        }
        return EFI_SUCCESS;
    }

    /* ---- gpt:<partition-guid>:<path> ---- */
    if (starts_with(s, "gpt:")) {
        char *guid = s + 4;
        /* Canonical GUID text form is 36 chars; followed by ':' then path. */
        if (guid[36] != ':') {
            serial_printf("volume_ref: gpt: expected ':' after 36-char GUID\n");
            return EFI_INVALID_PARAMETER;
        }
        guid[36] = '\0';
        if (!parse_guid(guid, out->gpt_partition_guid)) {
            serial_printf("volume_ref: gpt: malformed GUID\n");
            return EFI_INVALID_PARAMETER;
        }
        out->type = VOLUME_REF_GPT;
        out->path = guid + 37;
        if (*out->path != '/') {
            serial_printf("volume_ref: gpt: path must be absolute\n");
            return EFI_INVALID_PARAMETER;
        }
        return EFI_SUCCESS;
    }

    /* ---- mbr:<disk-sig8>/<part-idx>:<path> · mbr:<volume-serial8>/0:<path> ---- */
    if (starts_with(s, "mbr:")) {
        char *sig = s + 4;
        if (sig[8] != '/') {
            serial_printf("volume_ref: mbr: expected '/' after 8-char signature\n");
            return EFI_INVALID_PARAMETER;
        }
        if (!parse_hex32(sig, 8, &out->mbr_disk_signature)) {
            serial_printf("volume_ref: mbr: malformed disk signature\n");
            return EFI_INVALID_PARAMETER;
        }
        char *idx = sig + 9;
        if (idx[0] < '0' || idx[0] > '4' || idx[1] != ':') {
            serial_printf("volume_ref: mbr: partition index must be 0..4\n");
            return EFI_INVALID_PARAMETER;
        }
        out->mbr_partition_index = (UINT8)(idx[0] - '0');
        out->type = VOLUME_REF_MBR;
        out->path = idx + 2;
        if (*out->path != '/') {
            serial_printf("volume_ref: mbr: path must be absolute\n");
            return EFI_INVALID_PARAMETER;
        }
        return EFI_SUCCESS;
    }

    serial_printf("volume_ref: unknown scheme (expected meta:/pool:/gpt:/mbr:)\n");
    return EFI_INVALID_PARAMETER;
}

