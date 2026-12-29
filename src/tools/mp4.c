/*
 * mp4.c — fragmented MP4 through libavformat (see mp4.h).
 */
#include "tools/mp4.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "tools/avlib.h"       /* FFmpeg — dlopen (§avlib) */

struct mp4 {
    AVFormatContext *oc;
    AVStream        *st[3];          /* [track] — 1 video · 2 audio */
    AVRational       tb[3];          /* the units the caller gives (ms · 1/rate) — the muxer picks its own */
    UINT32           ntracks;
    int              err;            /* errno of the first failure */
    UINT64           bytes;
};

static int av_to_errno(int r) { return r == AVERROR(ENOSPC) ? ENOSPC : r < 0 && r > -4096 ? -r : EIO; }

mp4_t *mp4_create(const char *host_path, const char *title)
{
    /* O_EXCL first — never overwrite (avio_open would truncate) */
    int fd = open(host_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0) return NULL;
    close(fd);
    mp4_t *m = calloc(1, sizeof *m);
    if (!m) { unlink(host_path); errno = ENOMEM; return NULL; }
    if (avformat_alloc_output_context2(&m->oc, NULL, "mp4", host_path) < 0 || !m->oc) {
        free(m); unlink(host_path); errno = EINVAL; return NULL;
    }
    int r = avio_open(&m->oc->pb, host_path, AVIO_FLAG_WRITE);
    if (r < 0) { avformat_free_context(m->oc); free(m); unlink(host_path); errno = av_to_errno(r); return NULL; }
    if (title && *title) av_dict_set(&m->oc->metadata, "title", title, 0);
    av_dict_set(&m->oc->metadata, "encoder", "OS Adapter video capture", 0);
    return m;
}

UINT32 mp4_add_video_avc(mp4_t *m, UINT32 w, UINT32 h, const UINT8 *avcc, UINT32 avcc_len)
{
    if (m->ntracks >= 2) return 0;
    AVStream *s = avformat_new_stream(m->oc, NULL);
    if (!s) return 0;
    s->time_base = (AVRational){ 1, 1000 };
    AVCodecParameters *p = s->codecpar;
    p->codec_type = AVMEDIA_TYPE_VIDEO;
    p->codec_id   = AV_CODEC_ID_H264;
    p->width = (int)w; p->height = (int)h;
    p->color_primaries = AVCOL_PRI_BT709; p->color_trc = AVCOL_TRC_BT709; p->color_space = AVCOL_SPC_BT709;
    p->color_range = AVCOL_RANGE_MPEG;
    p->extradata = av_mallocz(avcc_len + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!p->extradata) return 0;
    memcpy(p->extradata, avcc, avcc_len); p->extradata_size = (int)avcc_len;
    m->st[++m->ntracks] = s;
    m->tb[m->ntracks] = (AVRational){ 1, 1000 };
    return m->ntracks;
}

UINT32 mp4_add_audio_aac(mp4_t *m, UINT32 rate, UINT32 channels, UINT32 bit_rate, INT32 initial_padding,
                         const UINT8 *asc, UINT32 asc_len)
{
    if (m->ntracks >= 2) return 0;
    AVStream *s = avformat_new_stream(m->oc, NULL);
    if (!s) return 0;
    s->time_base = (AVRational){ 1, (int)rate };
    AVCodecParameters *p = s->codecpar;
    p->codec_type  = AVMEDIA_TYPE_AUDIO;
    p->codec_id    = AV_CODEC_ID_AAC;
    p->sample_rate = (int)rate;
    av_channel_layout_default(&p->ch_layout, (int)channels);
    p->bit_rate    = bit_rate;
    p->frame_size  = 1024;
    p->initial_padding = initial_padding;
    p->extradata = av_mallocz(asc_len + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!p->extradata) return 0;
    memcpy(p->extradata, asc, asc_len); p->extradata_size = (int)asc_len;
    m->st[++m->ntracks] = s;
    m->tb[m->ntracks] = (AVRational){ 1, (int)rate };
    return m->ntracks;
}

BOOLEAN mp4_begin(mp4_t *m)
{
    AVDictionary *o = NULL;
    /* a fragment about every second (at a keyframe when one comes) — §6.2 */
    av_dict_set(&o, "movflags", "frag_keyframe+empty_moov+default_base_moof", 0);
    av_dict_set(&o, "frag_duration", "1000000", 0);
    av_dict_set(&o, "video_track_timescale", "1000", 0);   /* ms, as given — VFR needs no finer scale */
    int r = avformat_write_header(m->oc, &o);
    av_dict_free(&o);
    if (r < 0) { m->err = av_to_errno(r); return FALSE; }
    return TRUE;
}

BOOLEAN mp4_packet(mp4_t *m, UINT32 track, INT64 pts, INT64 dts, INT64 dur, BOOLEAN key,
                   const UINT8 *data, UINT32 len)
{
    if (m->err || track == 0 || track > m->ntracks) return FALSE;
    AVPacket *pk = av_packet_alloc();
    if (!pk) { m->err = ENOMEM; return FALSE; }
    if (av_new_packet(pk, (int)len) < 0) { av_packet_free(&pk); m->err = ENOMEM; return FALSE; }
    memcpy(pk->data, data, len);
    pk->stream_index = m->st[track]->index;
    pk->pts = pts; pk->dts = dts; pk->duration = dur;
    if (key) pk->flags |= AV_PKT_FLAG_KEY;
    av_packet_rescale_ts(pk, m->tb[track], m->st[track]->time_base);   /* write_header chose the track's */
    int r = av_interleaved_write_frame(m->oc, pk);     /* takes the packet */
    av_packet_free(&pk);
    if (r < 0) { m->err = av_to_errno(r); return FALSE; }
    if (m->oc->pb) {
        if (m->oc->pb->error < 0) { m->err = av_to_errno(m->oc->pb->error); return FALSE; }
        m->bytes = (UINT64)avio_tell(m->oc->pb);
    }
    return TRUE;
}

static void close_free(mp4_t *m)
{
    if (m->oc) {
        if (m->oc->pb) { m->bytes = (UINT64)avio_tell(m->oc->pb); avio_closep(&m->oc->pb); }
        avformat_free_context(m->oc);
    }
    free(m);
}

BOOLEAN mp4_finish(mp4_t *m)
{
    BOOLEAN ok = !m->err;
    if (ok) {
        int r = av_write_trailer(m->oc);
        if (r < 0 || (m->oc->pb && m->oc->pb->error < 0)) ok = FALSE;
    }
    close_free(m);
    return ok;
}

void mp4_abort(mp4_t *m)
{
    if (!m->err) av_interleaved_write_frame(m->oc, NULL);   /* what is buffered — no trailer */
    close_free(m);
}

UINT64 mp4_bytes(const mp4_t *m) { return m->bytes; }
int    mp4_errno(const mp4_t *m) { return m->err; }
