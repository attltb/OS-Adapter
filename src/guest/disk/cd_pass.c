/*
 * cd_pass.c — see cd_pass.h.
 */
#include "guest/disk/cd_pass.h"
#include "guest/disk/disk_internal.h"
#include "host/disk_optical.h"
#include "tools/serial.h"

#include <stdlib.h>
#include <string.h>

static host_optical_pkt_t g_p;
static UINT8  *g_buf;
static UINT8   g_dbt = 8;                /* data block type of the guest's write parameters (page 05) */
static struct { INT32 lba; UINT16 blk; } g_cue[100];             /* what each part of its cue sheet is written in */
static UINT32  g_ncue;

static UINT32 b16(const UINT8 *p) { return (UINT32)p[0] << 8 | p[1]; }
static UINT32 b24(const UINT8 *p) { return (UINT32)p[0] << 16 | b16(p + 1); }
static UINT32 b32(const UINT8 *p) { return b16(p) << 16 | b16(p + 2); }

BOOLEAN cd_drive_is_writer(const cd_backend_t *cd) { return disk_cd_drive_type(cd) == CD_TYPE_WRITER; }

/* MMC table «data block type codes» */
static UINT32 dbt_size(UINT8 t)
{
    static const UINT16 z[16] = { 2352, 2368, 2448, 2448, 0, 0, 0, 0, 2048, 2336, 2048, 2056, 2324, 2332, 0, 0 };
    return z[t & 15] ? z[t & 15] : 2048u;
}
/* MMC table «data form» of a cue sheet: main data in bits 5-0, subchannel in 7-6 */
static UINT16 form_size(UINT8 f)
{
    UINT32 n;
    switch (f & 0x3F) {
    case 0x00: case 0x01: case 0x11: case 0x31: case 0x21: n = 2352; break;
    case 0x10: case 0x20: n = 2048; break;
    case 0x30: n = 2336; break;
    default:   n = (f & 0x30) ? 2048 : 2352; break;
    }
    return (UINT16)(n + ((f & 0xC0) ? 96 : 0));
}
static UINT32 write_blk(INT32 lba)
{
    UINT32 b = dbt_size(g_dbt);
    for (UINT32 i = 0; i < g_ncue && lba >= g_cue[i].lba; i++) b = g_cue[i].blk;
    return b;
}

/* READ CD that the read path of our own cannot answer from the disc itself: any subchannel (ours is made up from the TOC — a
 * protection looks at the real one), parts of a sector, C2 pointers. */
static BOOLEAN read_cd_ours(cd_backend_t *cd, const UINT8 *c)
{
    const UINT32 lba = b32(c + 2), n = b24(c + 6);
    return !(c[10] & 7) && !(c[9] & 0x06) && ((c[9] & 0xF8) == 0xF8 || (c[9] & 0xF8) == 0x10 || (cd_lba_is_audio_track(cd, lba) && (c[9] & 0x10)))
        && (UINT64)lba + n <= cd->sector_count;
}
/* The most a READ CD block can be. */
static UINT32 read_cd_blk(cd_backend_t *cd, const UINT8 *c, UINT32 lba)
{
    static const UINT16 sub[8] = { 0, 96, 16, 0, 96, 0, 0, 0 };
    const UINT8 m = c[9] & 0xF8, want = (c[1] >> 2) & 7;
    const UINT32 c2 = (c[9] >> 1 & 3) == 1 ? 294u : (c[9] >> 1 & 3) == 2 ? 296u : 0u;
    UINT32 b = 0;
    if (want == 1 || ((m & 0x10) && cd_lba_is_audio_track(cd, lba))) b = m ? 2352 : 0;
    else {                                                       /* sync 12 · header 4 · subheader 8 · data · EDC/ECC */
        const BOOLEAN m2 = want >= 3;
        if (m & 0x80) b += 12;
        if (m & 0x20) b += 4;
        if ((m & 0x40) && (m2 || want == 0)) b += m2 ? 8 : 0;
        if (m & 0x10) b += want == 3 ? 2336 : want == 5 ? 2328 : 2048;
        if ((m & 0x08) && want != 3 && want != 5) b += m2 ? 280 : 288;
    }
    return b + c2 + sub[c[10] & 7];
}

BOOLEAN cd_pass_wants(cd_backend_t *cd, const UINT8 *c, BOOLEAN audio, BOOLEAN reads_cd, cd_pass_shape_t *s)
{
    const BOOLEAN w = cd_drive_is_writer(cd);
    s->out = FALSE; s->len = 0;
    if (!cd || !cd->real || !host_optical_can_packet()) return FALSE;
    /* ---- asked of any disc: a protection's questions ---- */
    switch (c[0]) {
    case 0xBE:
        if (reads_cd && read_cd_ours(cd, c)) return FALSE;
        s->len = b24(c + 6) * read_cd_blk(cd, c, b32(c + 2));
        return TRUE;
    case 0xB9: {                                                 /* READ CD MSF */
        const INT32 a = c[3] * 4500 + c[4] * 75 + c[5], z = c[6] * 4500 + c[7] * 75 + c[8];
        s->len = z > a ? (UINT32)(z - a) * read_cd_blk(cd, c, a > 150 ? (UINT32)(a - 150) : 0) : 0;
        return TRUE;
    }
    case 0x43: {
        const UINT8 f = (c[2] & 15) ? c[2] & 15 : c[9] >> 6;
        if (!w && f <= 1) return FALSE;
        s->len = b16(c + 7);
        return TRUE;
    }
    case 0x42: if (audio) return FALSE; s->len = b16(c + 7); return TRUE;
    case 0x2B: if (audio) return FALSE; return TRUE;             /* SEEK: how long it takes is a question too */
    case 0x44: s->len = b16(c + 7); return TRUE;                 /* READ HEADER */
    case 0x51: case 0x52: s->len = b16(c + 7); return TRUE;
    case 0xAD: case 0xA4: s->len = b16(c + 8); return TRUE;      /* READ DVD STRUCTURE · REPORT KEY */
    case 0xA3: s->out = TRUE; s->len = b16(c + 8); return TRUE;  /* SEND KEY */
    case 0xBB: case 0xA7: return TRUE;                           /* SET CD SPEED · SET READ AHEAD */
    case 0xB6: s->out = TRUE; s->len = b16(c + 9); return TRUE;  /* SET STREAMING */
    case 0xAC: s->len = 8u + b16(c + 8) * (c[10] == 3 ? 16u : c[10] == 0 ? 16u : 2048u); if (s->len > 65534) s->len = 65534; return TRUE;
    case 0x28: case 0xA8: {                                      /* a plain read, unless the TOC does not reach so far */
        const UINT32 n = c[0] == 0x28 ? b16(c + 7) : b32(c + 6);
        if (!w || (UINT64)b32(c + 2) + n <= cd->sector_count) return FALSE;
        s->len = n * CD_SECTOR_SIZE;
        return TRUE;
    }
    }
    if (!w) return FALSE;
    /* ---- the writer's ---- */
    switch (c[0]) {
    case 0x00: return !audio;
    case 0x03: s->len = c[4]; return !audio;
    case 0x23: s->len = b16(c + 7); return TRUE;
    case 0x25: s->len = 8; return TRUE;
    case 0x46: s->len = b16(c + 7); return TRUE;
    case 0x5A: s->len = b16(c + 7); return (c[2] & 0x3F) != 0x0E;       /* 0E: the audio volume, ours */
    case 0x55: s->out = TRUE; s->len = b16(c + 7); return TRUE;
    case 0x5C: s->len = b16(c + 7); return TRUE;
    case 0x04: s->out = TRUE; s->len = (c[1] & 0x10) ? 12 : 0; return TRUE;
    case 0x2A: s->out = TRUE; s->len = b16(c + 7) * write_blk((INT32)b32(c + 2)); return TRUE;
    case 0xAA: s->out = TRUE; s->len = b32(c + 6) * write_blk((INT32)b32(c + 2)); return TRUE;
    case 0x2E: s->out = TRUE; s->len = b16(c + 7) * CD_SECTOR_SIZE; return TRUE;
    case 0x5D: s->out = TRUE; s->len = b24(c + 6); return TRUE;
    case 0xBF: s->out = TRUE; s->len = b16(c + 8); return TRUE;
    case 0x2F: case 0x35: case 0x53: case 0x58: case 0x5B: case 0xA1: return TRUE;
    case 0x54: s->out = TRUE; s->len = b16(c + 7) * 8; return TRUE;
    }
    return FALSE;
}

void cd_pass_fix_len(const UINT8 *c, cd_pass_shape_t *s, UINT32 have)
{
    const UINT32 n = c[0] == 0x2A ? b16(c + 7) : c[0] == 0xAA ? b32(c + 6) : 0;
    if (!s->out || !n || have == s->len || have % n) return;
    const UINT32 b = have / n;
    if (b == 2048 || b == 2056 || (b >= 2324 && b <= 2448)) s->len = have;
}

UINT8 *cd_pass_buf(void)
{
    if (host_optical_packet_busy()) return NULL;
    if (!g_buf) g_buf = (UINT8 *)calloc(1, CD_PASS_BUF);
    return g_buf;
}

/* The block size of the writes to come is said here, not in the writes. */
static void learn(const UINT8 *c, UINT32 len)
{
    if (c[0] == 0x55 && len >= 8) {
        const UINT32 at = 8 + b16(g_buf + 6);
        if (at + 5 <= len && (g_buf[at] & 0x3F) == 5) { g_dbt = g_buf[at + 4] & 15; g_ncue = 0; }
    } else if (c[0] == 0x5D) {
        g_ncue = 0;
        for (UINT32 i = 0; i + 8 <= len && g_ncue < 100; i += 8) {
            const UINT8 *e = g_buf + i;
            const INT32 lba = e[5] * 4500 + e[6] * 75 + e[7] - 150;
            if (e[1] == 0 || e[1] == 0xAA) continue;
            if (g_ncue && g_cue[g_ncue - 1].blk == form_size(e[3])) continue;
            g_cue[g_ncue].lba = lba; g_cue[g_ncue++].blk = form_size(e[3]);
        }
    }
}

BOOLEAN cd_pass_send(const UINT8 *c, const cd_pass_shape_t *s)
{
    if (host_optical_packet_busy() || !g_buf || s->len > CD_PASS_BUF) return FALSE;
    if (s->out) learn(c, s->len);
    else memset(g_buf, 0, s->len);
    memset(&g_p, 0, sizeof g_p);
    /* The CDB length goes by the group code, as the drive counts it. */
    g_p.ncdb = c[0] < 0x20 ? 6 : c[0] < 0x60 ? 10 : 12;
    memcpy(g_p.cdb, c, g_p.ncdb);
    g_p.out = s->out; g_p.buf = g_buf; g_p.len = s->len;
    switch (c[0]) {                                              /* the ones that may take the whole disc */
    case 0xA1: case 0x04: case 0x5B: case 0x35: case 0x58: case 0x53: g_p.ms = 90 * 60 * 1000; break;
    case 0x54: case 0x2A: case 0xAA: case 0x2E: case 0x5D: case 0xBF: g_p.ms = 200 * 1000; break;
    default:   g_p.ms = 60 * 1000; break;
    }
    return host_optical_packet(&g_p);
}

BOOLEAN cd_pass_done(void) { return __atomic_load_n(&g_p.done, __ATOMIC_ACQUIRE) != 0; }

UINT32 cd_pass_result(UINT8 *key, UINT8 *asc, UINT8 *ascq, const UINT8 **sense)
{
    *key = *asc = *ascq = 0;
    *sense = g_p.sense;
    if (g_p.err) {
        if (g_p.err == 0xFF00) { *key = 2; *asc = 0x3A; memset(g_p.sense, 0, sizeof g_p.sense); }
        else { *key = (UINT8)(g_p.err >> 8); *asc = (UINT8)g_p.err; *ascq = g_p.sense[13]; }
        return 0;
    }
    return g_p.out ? 0 : g_p.got;
}
