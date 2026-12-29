/*
 * mkv.c — Matroska writer (see mkv.h).  IDs and layout: the Matroska / EBML specs (RFC 8794 ·
 * RFC 9559).  No dependency — the element set a recorder needs is small.
 */
#include "tools/mkv.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ---- element IDs ---------------------------------------------------------------- */
#define ID_EBML              0x1A45DFA3u
#define ID_EBMLVERSION       0x4286u
#define ID_EBMLREADVERSION   0x42F7u
#define ID_EBMLMAXIDLENGTH   0x42F2u
#define ID_EBMLMAXSIZELENGTH 0x42F3u
#define ID_DOCTYPE           0x4282u
#define ID_DOCTYPEVERSION    0x4287u
#define ID_DOCTYPEREADVER    0x4285u
#define ID_SEGMENT           0x18538067u
#define ID_SEEKHEAD          0x114D9B74u
#define ID_SEEK              0x4DBBu
#define ID_SEEKID            0x53ABu
#define ID_SEEKPOSITION      0x53ACu
#define ID_INFO              0x1549A966u
#define ID_TIMESTAMPSCALE    0x2AD7B1u
#define ID_MUXINGAPP         0x4D80u
#define ID_WRITINGAPP        0x5741u
#define ID_DURATION          0x4489u
#define ID_DATEUTC           0x4461u
#define ID_TITLE             0x7BA9u
#define ID_TRACKS            0x1654AE6Bu
#define ID_TRACKENTRY        0xAEu
#define ID_TRACKNUMBER       0xD7u
#define ID_TRACKUID          0x73C5u
#define ID_TRACKTYPE         0x83u
#define ID_FLAGLACING        0x9Cu
#define ID_CODECID           0x86u
#define ID_CODECPRIVATE      0x63A2u
#define ID_VIDEO             0xE0u
#define ID_PIXELWIDTH        0xB0u
#define ID_PIXELHEIGHT       0xBAu
#define ID_COLOUR            0x55B0u
#define ID_MATRIXCOEFF       0x55B1u
#define ID_RANGE             0x55B9u
#define ID_TRANSFERCHAR      0x55BAu
#define ID_PRIMARIES         0x55BBu
#define ID_AUDIO             0xE1u
#define ID_SAMPLINGFREQ      0xB5u
#define ID_CHANNELS          0x9Fu
#define ID_BITDEPTH          0x6264u
#define ID_CLUSTER           0x1F43B675u
#define ID_TIMESTAMP         0xE7u
#define ID_SIMPLEBLOCK       0xA3u
#define ID_CUES              0x1C53BB6Bu
#define ID_CUEPOINT          0xBBu
#define ID_CUETIME           0xB3u
#define ID_CUETRACKPOS       0xB7u
#define ID_CUETRACK          0xF7u
#define ID_CUECLUSTERPOS     0xF1u
#define ID_VOID              0xECu

#define SEEKHEAD_RESERVE 96u          /* Void reserved after the Segment header for the SeekHead */
#define CLUSTER_MS       1000         /* a keyframe this far into a cluster starts the next one */
#define CLUSTER_REL_MAX  30000        /* SimpleBlock's relative time is int16 */
#define CLUSTER_MAX_MS   5000         /* …and no keyframe for this long (a still screen · audio only) */

/* ---- growable byte buffer ---------------------------------------------------------- */
typedef struct { UINT8 *p; size_t n, cap; BOOLEAN oom; } buf_t;

static void b_need(buf_t *b, size_t more)
{
    if (b->n + more <= b->cap) return;
    size_t c = b->cap ? b->cap : 4096;
    while (c < b->n + more) c *= 2;
    UINT8 *q = realloc(b->p, c);
    if (!q) { b->oom = TRUE; return; }
    b->p = q; b->cap = c;
}
static void b_put(buf_t *b, const void *d, size_t len)
{
    b_need(b, len);
    if (b->oom) return;
    memcpy(b->p + b->n, d, len); b->n += len;
}
static void b_u8(buf_t *b, UINT8 v) { b_put(b, &v, 1); }
static void b_id(buf_t *b, UINT32 id)
{
    if (id > 0xFFFFFFu) b_u8(b, (UINT8)(id >> 24));
    if (id > 0xFFFFu)   b_u8(b, (UINT8)(id >> 16));
    if (id > 0xFFu)     b_u8(b, (UINT8)(id >> 8));
    b_u8(b, (UINT8)id);
}
/* EBML variable-size integer, shortest form (never the all-ones «unknown» pattern). */
static void b_size(buf_t *b, UINT64 v)
{
    int len = 1;
    while (len < 8 && v >= (1ull << (7 * len)) - 1) len++;
    UINT64 x = v | (1ull << (7 * len));
    for (int i = len - 1; i >= 0; i--) b_u8(b, (UINT8)(x >> (8 * i)));
}
static void b_uint(buf_t *b, UINT32 id, UINT64 v)
{
    int len = 1;
    while (len < 8 && (v >> (8 * len))) len++;
    b_id(b, id); b_size(b, (UINT64)len);
    for (int i = len - 1; i >= 0; i--) b_u8(b, (UINT8)(v >> (8 * i)));
}
static void b_float(buf_t *b, UINT32 id, double d)
{
    UINT64 x; memcpy(&x, &d, 8);
    b_id(b, id); b_size(b, 8);
    for (int i = 7; i >= 0; i--) b_u8(b, (UINT8)(x >> (8 * i)));
}
static void b_bin(buf_t *b, UINT32 id, const void *d, size_t len)
{
    b_id(b, id); b_size(b, len); b_put(b, d, len);
}
static void b_str(buf_t *b, UINT32 id, const char *s) { b_bin(b, id, s, strlen(s)); }
static void b_master(buf_t *b, UINT32 id, const buf_t *child)
{
    b_id(b, id); b_size(b, child->n); b_put(b, child->p, child->n);
}
static void b_free(buf_t *b) { free(b->p); b->p = NULL; b->n = b->cap = 0; }

/* ---- the writer -------------------------------------------------------------------- */
#define MKV_MAX_TRACKS 4
typedef struct { UINT64 time_ms, cluster_pos; } cue_t;

struct mkv {
    int     fd;
    BOOLEAN io_err;
    int     io_errno;               /* the errno of the first failure (ENOSPC …) */
    char    title[128];
    buf_t   tracks;                 /* TrackEntry children, concatenated */
    UINT32  ntracks, video_track;
    UINT64  seg_size_pos;           /* file offset of the Segment size vint (8 bytes) */
    UINT64  seg_data;               /* file offset of the Segment payload */
    UINT64  seekhead_pos;           /* file offset of the reserved Void */
    UINT64  info_pos, tracks_pos;   /* relative to seg_data */
    UINT64  duration_pos;           /* file offset of Duration's 8-byte payload */
    UINT64  file_pos;               /* bytes written */
    buf_t   cl;                     /* the open cluster's blocks */
    BOOLEAN cl_open;
    INT64   cl_ts;                  /* its Timestamp */
    BOOLEAN cl_key;                 /* it starts with a video keyframe */
    cue_t  *cues; UINT32 ncues, cues_cap;
};

static void f_write(mkv_t *m, const void *d, size_t len)
{
    const UINT8 *p = d;
    while (len && !m->io_err) {
        ssize_t w = write(m->fd, p, len);
        if (w < 0) { if (errno == EINTR) continue; m->io_err = TRUE; m->io_errno = errno; break; }
        p += w; len -= (size_t)w; m->file_pos += (UINT64)w;
    }
}
static void f_pwrite(mkv_t *m, UINT64 off, const void *d, size_t len)
{
    if (m->io_err) return;
    if (pwrite(m->fd, d, len, (off_t)off) != (ssize_t)len) { m->io_err = TRUE; m->io_errno = errno ? errno : EIO; }
}

mkv_t *mkv_create(const char *host_path, const char *title)
{
    int fd = open(host_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0) return NULL;
    mkv_t *m = calloc(1, sizeof *m);
    if (!m) { close(fd); unlink(host_path); errno = ENOMEM; return NULL; }
    m->fd = fd;
    if (title) { strncpy(m->title, title, sizeof m->title - 1); }
    return m;
}

static UINT64 track_uid(UINT32 n)
{
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    UINT64 x = ((UINT64)ts.tv_sec << 20) ^ (UINT64)ts.tv_nsec ^ ((UINT64)n * 0x9E3779B97F4A7C15ull);
    return x ? x : 1;
}

UINT32 mkv_add_video_avc(mkv_t *m, UINT32 w, UINT32 h, const UINT8 *avcc, UINT32 avcc_len)
{
    if (m->ntracks >= MKV_MAX_TRACKS) return 0;
    UINT32 n = ++m->ntracks;
    buf_t e = {0}, v = {0}, c = {0};
    b_uint(&e, ID_TRACKNUMBER, n);
    b_uint(&e, ID_TRACKUID, track_uid(n));
    b_uint(&e, ID_TRACKTYPE, 1);
    b_uint(&e, ID_FLAGLACING, 0);
    b_str (&e, ID_CODECID, "V_MPEG4/ISO/AVC");
    b_bin (&e, ID_CODECPRIVATE, avcc, avcc_len);
    b_uint(&v, ID_PIXELWIDTH, w);
    b_uint(&v, ID_PIXELHEIGHT, h);
    b_uint(&c, ID_MATRIXCOEFF, 1);      /* BT.709 — the encoder converts with it */
    b_uint(&c, ID_RANGE, 1);            /* limited (16–235) */
    b_uint(&c, ID_TRANSFERCHAR, 1);
    b_uint(&c, ID_PRIMARIES, 1);
    b_master(&v, ID_COLOUR, &c);
    b_master(&e, ID_VIDEO, &v);
    b_master(&m->tracks, ID_TRACKENTRY, &e);
    b_free(&e); b_free(&v); b_free(&c);
    if (!m->video_track) m->video_track = n;
    return n;
}

UINT32 mkv_add_audio(mkv_t *m, const char *codec_id, UINT32 rate, UINT32 channels, UINT32 bits,
                     const UINT8 *priv, UINT32 priv_len)
{
    if (m->ntracks >= MKV_MAX_TRACKS) return 0;
    UINT32 n = ++m->ntracks;
    buf_t e = {0}, a = {0};
    b_uint(&e, ID_TRACKNUMBER, n);
    b_uint(&e, ID_TRACKUID, track_uid(n));
    b_uint(&e, ID_TRACKTYPE, 2);
    b_uint(&e, ID_FLAGLACING, 0);
    b_str (&e, ID_CODECID, codec_id);
    if (priv && priv_len) b_bin(&e, ID_CODECPRIVATE, priv, priv_len);
    b_float(&a, ID_SAMPLINGFREQ, (double)rate);
    b_uint(&a, ID_CHANNELS, channels);
    if (bits) b_uint(&a, ID_BITDEPTH, bits);
    b_master(&e, ID_AUDIO, &a);
    b_master(&m->tracks, ID_TRACKENTRY, &e);
    b_free(&e); b_free(&a);
    return n;
}

BOOLEAN mkv_begin(mkv_t *m)
{
    buf_t h = {0}, c = {0};
    b_uint(&c, ID_EBMLVERSION, 1);
    b_uint(&c, ID_EBMLREADVERSION, 1);
    b_uint(&c, ID_EBMLMAXIDLENGTH, 4);
    b_uint(&c, ID_EBMLMAXSIZELENGTH, 8);
    b_str (&c, ID_DOCTYPE, "matroska");
    b_uint(&c, ID_DOCTYPEVERSION, 4);
    b_uint(&c, ID_DOCTYPEREADVER, 2);
    b_master(&h, ID_EBML, &c);
    b_free(&c);

    /* Segment, size «unknown» (8-byte vint, all ones) — patched by mkv_finish */
    b_id(&h, ID_SEGMENT);
    m->seg_size_pos = h.n;
    { static const UINT8 unk[8] = { 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF }; b_put(&h, unk, 8); }
    m->seg_data = h.n;

    /* room for the SeekHead — a Void until mkv_finish knows where the Cues are */
    m->seekhead_pos = h.n;
    b_id(&h, ID_VOID); b_size(&h, SEEKHEAD_RESERVE - 2);
    { UINT8 z[SEEKHEAD_RESERVE - 2]; memset(z, 0, sizeof z); b_put(&h, z, sizeof z); }

    /* Info */
    m->info_pos = h.n - m->seg_data;
    buf_t i = {0};
    b_uint(&i, ID_TIMESTAMPSCALE, 1000000);
    b_str (&i, ID_MUXINGAPP, "OS Adapter");
    b_str (&i, ID_WRITINGAPP, "OS Adapter video capture");
    if (m->title[0]) b_str(&i, ID_TITLE, m->title);
    {   /* DateUTC — ns since 2001-01-01 */
        time_t now = time(NULL);
        INT64 ns = ((INT64)now - 978307200ll) * 1000000000ll;
        b_id(&i, ID_DATEUTC); b_size(&i, 8);
        for (int k = 7; k >= 0; k--) b_u8(&i, (UINT8)((UINT64)ns >> (8 * k)));
    }
    size_t dur_in_i = i.n + 3;           /* ID (2) + size (1) precede the payload */
    b_float(&i, ID_DURATION, 0.0);
    b_id(&h, ID_INFO); b_size(&h, i.n);
    m->duration_pos = h.n + dur_in_i;
    b_put(&h, i.p, i.n);
    b_free(&i);

    m->tracks_pos = h.n - m->seg_data;
    b_master(&h, ID_TRACKS, &m->tracks);

    BOOLEAN ok = !h.oom && !m->tracks.oom;
    if (ok) f_write(m, h.p, h.n);
    b_free(&h);
    return ok && !m->io_err;
}

static void cluster_flush(mkv_t *m)
{
    if (!m->cl_open) return;
    UINT64 pos = m->file_pos - m->seg_data;
    buf_t h = {0};
    b_id(&h, ID_CLUSTER);
    buf_t ts = {0};
    b_uint(&ts, ID_TIMESTAMP, (UINT64)(m->cl_ts < 0 ? 0 : m->cl_ts));
    b_size(&h, ts.n + m->cl.n);
    b_put(&h, ts.p, ts.n);
    if (!h.oom && !m->cl.oom) {
        f_write(m, h.p, h.n);
        f_write(m, m->cl.p, m->cl.n);
    } else { m->io_err = TRUE; m->io_errno = ENOMEM; }
    b_free(&h); b_free(&ts);
    if (m->cl_key) {
        if (m->ncues == m->cues_cap) {
            UINT32 nc = m->cues_cap ? m->cues_cap * 2 : 256;
            cue_t *q = realloc(m->cues, nc * sizeof *q);
            if (q) { m->cues = q; m->cues_cap = nc; }
        }
        if (m->ncues < m->cues_cap) m->cues[m->ncues++] = (cue_t){ (UINT64)(m->cl_ts < 0 ? 0 : m->cl_ts), pos };
    }
    m->cl.n = 0;
    m->cl_open = FALSE;
}

BOOLEAN mkv_block(mkv_t *m, UINT32 track, INT64 pts_ms, BOOLEAN key, const UINT8 *data, UINT32 len)
{
    if (m->io_err) return FALSE;
    BOOLEAN vkey = key && track == m->video_track;
    if (m->cl_open) {
        INT64 rel = pts_ms - m->cl_ts;
        if ((vkey && rel >= CLUSTER_MS) || rel >= CLUSTER_MAX_MS || rel > CLUSTER_REL_MAX || rel < -CLUSTER_REL_MAX ||
            m->cl.n > (64u << 20))
            cluster_flush(m);
    }
    if (!m->cl_open) {
        m->cl_open = TRUE;
        m->cl_ts   = pts_ms < 0 ? 0 : pts_ms;
        m->cl_key  = vkey;
    }
    INT64 rel = pts_ms - m->cl_ts;
    b_id(&m->cl, ID_SIMPLEBLOCK);
    b_size(&m->cl, 4 + (UINT64)len);
    b_u8(&m->cl, (UINT8)(0x80 | track));          /* track number as a 1-byte vint */
    b_u8(&m->cl, (UINT8)((UINT16)(INT16)rel >> 8));
    b_u8(&m->cl, (UINT8)((UINT16)(INT16)rel));
    b_u8(&m->cl, key ? 0x80 : 0x00);
    b_put(&m->cl, data, len);
    if (m->cl.oom) { m->io_err = TRUE; m->io_errno = ENOMEM; }
    return !m->io_err;
}

static void finish_close(mkv_t *m)
{
    if (m->fd >= 0) { fsync(m->fd); close(m->fd); }
    b_free(&m->tracks); b_free(&m->cl); free(m->cues); free(m);
}

BOOLEAN mkv_finish(mkv_t *m, INT64 duration_ms)
{
    cluster_flush(m);

    /* Cues */
    UINT64 cues_pos = m->file_pos - m->seg_data;
    buf_t cues = {0};
    for (UINT32 i = 0; i < m->ncues; i++) {
        buf_t cp = {0}, tp = {0};
        b_uint(&tp, ID_CUETRACK, m->video_track);
        b_uint(&tp, ID_CUECLUSTERPOS, m->cues[i].cluster_pos);
        b_uint(&cp, ID_CUETIME, m->cues[i].time_ms);
        b_master(&cp, ID_CUETRACKPOS, &tp);
        b_master(&cues, ID_CUEPOINT, &cp);
        b_free(&cp); b_free(&tp);
    }
    BOOLEAN have_cues = m->ncues > 0 && !cues.oom;
    if (have_cues) {
        buf_t h = {0};
        b_master(&h, ID_CUES, &cues);
        if (!h.oom) f_write(m, h.p, h.n);
        b_free(&h);
    }
    b_free(&cues);

    /* SeekHead into the reserved Void */
    {
        buf_t sh = {0};
        struct { UINT32 id; UINT64 pos; } ent[3] = {
            { ID_INFO, m->info_pos }, { ID_TRACKS, m->tracks_pos }, { ID_CUES, cues_pos } };
        for (int k = 0; k < (have_cues ? 3 : 2); k++) {
            buf_t s = {0}, idb = {0};
            b_id(&idb, ent[k].id);
            b_bin(&s, ID_SEEKID, idb.p, idb.n);
            b_uint(&s, ID_SEEKPOSITION, ent[k].pos);
            b_master(&sh, ID_SEEK, &s);
            b_free(&s); b_free(&idb);
        }
        buf_t out = {0};
        b_master(&out, ID_SEEKHEAD, &sh);
        if (!out.oom && out.n + 2 <= SEEKHEAD_RESERVE) {
            size_t left = SEEKHEAD_RESERVE - out.n;       /* a Void fills the rest (≥ 2 bytes) */
            b_id(&out, ID_VOID); b_size(&out, left - 2);
            while (out.n < SEEKHEAD_RESERVE) b_u8(&out, 0);
            if (!out.oom && out.n == SEEKHEAD_RESERVE) f_pwrite(m, m->seekhead_pos, out.p, out.n);
        }
        b_free(&sh); b_free(&out);
    }

    /* Duration */
    {
        double d = (double)(duration_ms < 0 ? 0 : duration_ms);
        UINT64 x; memcpy(&x, &d, 8);
        UINT8 be[8]; for (int k = 0; k < 8; k++) be[k] = (UINT8)(x >> (8 * (7 - k)));
        f_pwrite(m, m->duration_pos, be, 8);
    }
    /* Segment size */
    {
        UINT64 sz = m->file_pos - m->seg_data;
        UINT8 v[8]; v[0] = 0x01;
        for (int k = 1; k < 8; k++) v[k] = (UINT8)(sz >> (8 * (7 - k)));
        f_pwrite(m, m->seg_size_pos, v, 8);
    }
    BOOLEAN ok = !m->io_err;
    finish_close(m);
    return ok;
}

void mkv_abort(mkv_t *m)
{
    if (!m) return;
    cluster_flush(m);
    finish_close(m);
}

UINT64 mkv_bytes(const mkv_t *m) { return m->file_pos + m->cl.n; }
int    mkv_errno(const mkv_t *m) { return m->io_errno; }
