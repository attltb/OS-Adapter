/*
 * tools/avlib.h — the video-capture libraries (FFmpeg · x264 · libFLAC), loaded with dlopen
 * when a recording starts or a recorded file is probed, not linked (§avlib, 2026-11-24).
 *
 * Why: linked, they put ~120 MB of shared libraries (x265 · codec2 · SvtAv1 · ICU …) into the
 * appliance initramfs that every boot — the Manager's too — reads off the boot disk first.
 * Like Mesa they now live in the install folder's boot/ (FFMPEG/, appliance-init puts it on
 * LD_LIBRARY_PATH) and their absence only means «no video capture».
 *
 * Use: include this INSTEAD of the library headers' symbols — after it, every name below
 * calls through the pointer avlib_load() filled.  Call avlib_load() first; FALSE = not here.
 * (x264_encoder_open is a macro for x264_encoder_open_<X264_BUILD> — the dlsym name follows.)
 */
#ifndef TOOLS_AVLIB_H
#define TOOLS_AVLIB_H

#include <stddef.h>
#include <stdint.h>   /* x264.h wants it first */
#include <x264.h>
#include <FLAC/stream_encoder.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mem.h>

/* TRUE when all three libraries and every symbol are there (once loaded, stays loaded).
 * On FALSE `err` says which library / symbol was missing. */
int avlib_load(char *err, size_t cap);

#define AVLIB_LIST(X) \
    X(avutil, av_channel_layout_copy) \
    X(avutil, av_channel_layout_default) \
    X(avutil, av_dict_free) \
    X(avutil, av_dict_set) \
    X(avutil, av_frame_alloc) \
    X(avutil, av_frame_free) \
    X(avutil, av_frame_get_buffer) \
    X(avformat, av_interleaved_write_frame) \
    X(avutil, av_mallocz) \
    X(avcodec, av_new_packet) \
    X(avcodec, av_packet_alloc) \
    X(avcodec, av_packet_free) \
    X(avcodec, av_packet_rescale_ts) \
    X(avcodec, av_packet_unref) \
    X(avformat, av_write_trailer) \
    X(avcodec, avcodec_alloc_context3) \
    X(avcodec, avcodec_find_encoder) \
    X(avcodec, avcodec_free_context) \
    X(avcodec, avcodec_get_name) \
    X(avcodec, avcodec_open2) \
    X(avcodec, avcodec_receive_packet) \
    X(avcodec, avcodec_send_frame) \
    X(avformat, avformat_alloc_output_context2) \
    X(avformat, avformat_close_input) \
    X(avformat, avformat_find_stream_info) \
    X(avformat, avformat_free_context) \
    X(avformat, avformat_new_stream) \
    X(avformat, avformat_open_input) \
    X(avformat, avformat_write_header) \
    X(avformat, avio_closep) \
    X(avformat, avio_open) \
    X(avformat, avio_seek) \
    X(x264, x264_encoder_close) \
    X(x264, x264_encoder_delayed_frames) \
    X(x264, x264_encoder_encode) \
    X(x264, x264_encoder_headers) \
    X(x264, x264_encoder_open) \
    X(x264, x264_encoder_reconfig) \
    X(x264, x264_param_apply_profile) \
    X(x264, x264_param_default_preset) \
    X(x264, x264_picture_alloc) \
    X(x264, x264_picture_clean) \
    X(flac, FLAC__stream_encoder_delete) \
    X(flac, FLAC__stream_encoder_finish) \
    X(flac, FLAC__stream_encoder_init_stream) \
    X(flac, FLAC__stream_encoder_new) \
    X(flac, FLAC__stream_encoder_process_interleaved) \
    X(flac, FLAC__stream_encoder_set_bits_per_sample) \
    X(flac, FLAC__stream_encoder_set_blocksize) \
    X(flac, FLAC__stream_encoder_set_channels) \
    X(flac, FLAC__stream_encoder_set_compression_level) \
    X(flac, FLAC__stream_encoder_set_sample_rate) \
    X(flac, FLAC__stream_encoder_set_streamable_subset) \

#define AVLIB_DECL(L, n) extern __typeof__(n) *avl_##n;
AVLIB_LIST(AVLIB_DECL)

#ifndef AVLIB_IMPL
#undef av_channel_layout_copy
#define av_channel_layout_copy (*avl_av_channel_layout_copy)
#undef av_channel_layout_default
#define av_channel_layout_default (*avl_av_channel_layout_default)
#undef av_dict_free
#define av_dict_free (*avl_av_dict_free)
#undef av_dict_set
#define av_dict_set (*avl_av_dict_set)
#undef av_frame_alloc
#define av_frame_alloc (*avl_av_frame_alloc)
#undef av_frame_free
#define av_frame_free (*avl_av_frame_free)
#undef av_frame_get_buffer
#define av_frame_get_buffer (*avl_av_frame_get_buffer)
#undef av_interleaved_write_frame
#define av_interleaved_write_frame (*avl_av_interleaved_write_frame)
#undef av_mallocz
#define av_mallocz (*avl_av_mallocz)
#undef av_new_packet
#define av_new_packet (*avl_av_new_packet)
#undef av_packet_alloc
#define av_packet_alloc (*avl_av_packet_alloc)
#undef av_packet_free
#define av_packet_free (*avl_av_packet_free)
#undef av_packet_rescale_ts
#define av_packet_rescale_ts (*avl_av_packet_rescale_ts)
#undef av_packet_unref
#define av_packet_unref (*avl_av_packet_unref)
#undef av_write_trailer
#define av_write_trailer (*avl_av_write_trailer)
#undef avcodec_alloc_context3
#define avcodec_alloc_context3 (*avl_avcodec_alloc_context3)
#undef avcodec_find_encoder
#define avcodec_find_encoder (*avl_avcodec_find_encoder)
#undef avcodec_free_context
#define avcodec_free_context (*avl_avcodec_free_context)
#undef avcodec_get_name
#define avcodec_get_name (*avl_avcodec_get_name)
#undef avcodec_open2
#define avcodec_open2 (*avl_avcodec_open2)
#undef avcodec_receive_packet
#define avcodec_receive_packet (*avl_avcodec_receive_packet)
#undef avcodec_send_frame
#define avcodec_send_frame (*avl_avcodec_send_frame)
#undef avformat_alloc_output_context2
#define avformat_alloc_output_context2 (*avl_avformat_alloc_output_context2)
#undef avformat_close_input
#define avformat_close_input (*avl_avformat_close_input)
#undef avformat_find_stream_info
#define avformat_find_stream_info (*avl_avformat_find_stream_info)
#undef avformat_free_context
#define avformat_free_context (*avl_avformat_free_context)
#undef avformat_new_stream
#define avformat_new_stream (*avl_avformat_new_stream)
#undef avformat_open_input
#define avformat_open_input (*avl_avformat_open_input)
#undef avformat_write_header
#define avformat_write_header (*avl_avformat_write_header)
#undef avio_closep
#define avio_closep (*avl_avio_closep)
#undef avio_open
#define avio_open (*avl_avio_open)
#undef avio_seek
#define avio_seek (*avl_avio_seek)
/* avio_tell is an inline in avio.h (avio_seek(s, 0, SEEK_CUR)) — no symbol to dlsym. */
#undef avio_tell
#define avio_tell(s) avio_seek((s), 0, SEEK_CUR)
#undef x264_encoder_close
#define x264_encoder_close (*avl_x264_encoder_close)
#undef x264_encoder_delayed_frames
#define x264_encoder_delayed_frames (*avl_x264_encoder_delayed_frames)
#undef x264_encoder_encode
#define x264_encoder_encode (*avl_x264_encoder_encode)
#undef x264_encoder_headers
#define x264_encoder_headers (*avl_x264_encoder_headers)
#undef x264_encoder_open
#define x264_encoder_open (*avl_x264_encoder_open)
#undef x264_encoder_reconfig
#define x264_encoder_reconfig (*avl_x264_encoder_reconfig)
#undef x264_param_apply_profile
#define x264_param_apply_profile (*avl_x264_param_apply_profile)
#undef x264_param_default_preset
#define x264_param_default_preset (*avl_x264_param_default_preset)
#undef x264_picture_alloc
#define x264_picture_alloc (*avl_x264_picture_alloc)
#undef x264_picture_clean
#define x264_picture_clean (*avl_x264_picture_clean)
#undef FLAC__stream_encoder_delete
#define FLAC__stream_encoder_delete (*avl_FLAC__stream_encoder_delete)
#undef FLAC__stream_encoder_finish
#define FLAC__stream_encoder_finish (*avl_FLAC__stream_encoder_finish)
#undef FLAC__stream_encoder_init_stream
#define FLAC__stream_encoder_init_stream (*avl_FLAC__stream_encoder_init_stream)
#undef FLAC__stream_encoder_new
#define FLAC__stream_encoder_new (*avl_FLAC__stream_encoder_new)
#undef FLAC__stream_encoder_process_interleaved
#define FLAC__stream_encoder_process_interleaved (*avl_FLAC__stream_encoder_process_interleaved)
#undef FLAC__stream_encoder_set_bits_per_sample
#define FLAC__stream_encoder_set_bits_per_sample (*avl_FLAC__stream_encoder_set_bits_per_sample)
#undef FLAC__stream_encoder_set_blocksize
#define FLAC__stream_encoder_set_blocksize (*avl_FLAC__stream_encoder_set_blocksize)
#undef FLAC__stream_encoder_set_channels
#define FLAC__stream_encoder_set_channels (*avl_FLAC__stream_encoder_set_channels)
#undef FLAC__stream_encoder_set_compression_level
#define FLAC__stream_encoder_set_compression_level (*avl_FLAC__stream_encoder_set_compression_level)
#undef FLAC__stream_encoder_set_sample_rate
#define FLAC__stream_encoder_set_sample_rate (*avl_FLAC__stream_encoder_set_sample_rate)
#undef FLAC__stream_encoder_set_streamable_subset
#define FLAC__stream_encoder_set_streamable_subset (*avl_FLAC__stream_encoder_set_streamable_subset)
#endif
#endif
