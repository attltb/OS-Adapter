/*
 * audio_capture.c — RIFF/WAVE ring-buffer dump for off-host sound
 * analysis.  See audio_capture.h.
 */

#include "guest/sound/audio_capture.h"
#include "guest/sound/audio.h"
#include "fs/meta.h"
#include "tools/pmm.h"
#include "tools/serial.h"
#include "tools/debug/config.h"

#if DEBUG_MODE >= 1

/* ================================================================== */
/* Ring state                                                          */
/* ================================================================== */

static INT16  *ring;            /* PMM-allocated, AUDIO_CAPTURE_SAMPLES big */
static UINT32  ring_samples;    /* total INT16 samples in the ring */
static UINT32  write_idx;       /* next-write index, wraps at ring_samples */
static UINT64  total_written;   /* lifetime sample counter for "filled?" */

/* ================================================================== */
/* RIFF / WAVE header (PCM, INT16 LE)                                  */
/* ================================================================== */

/* Little-endian helpers — we run little-endian so just memcpy-style. */
static void le32(UINT8 *p, UINT32 v)
{
    p[0] = (UINT8)( v        & 0xFF);
    p[1] = (UINT8)((v >>  8) & 0xFF);
    p[2] = (UINT8)((v >> 16) & 0xFF);
    p[3] = (UINT8)((v >> 24) & 0xFF);
}
static void le16(UINT8 *p, UINT16 v)
{
    p[0] = (UINT8)( v        & 0xFF);
    p[1] = (UINT8)((v >>  8) & 0xFF);
}

/* WAVE header is 44 bytes: 12 RIFF + 24 fmt + 8 data sub-chunk hdr. */
#define WAV_HDR_BYTES 44

static void build_wav_header(UINT8 *h, UINT32 payload_bytes)
{
    /* RIFF chunk */
    h[0] = 'R'; h[1] = 'I'; h[2] = 'F'; h[3] = 'F';
    le32(&h[4], WAV_HDR_BYTES - 8 + payload_bytes);
    h[8] = 'W'; h[9] = 'A'; h[10] = 'V'; h[11] = 'E';
    /* fmt sub-chunk */
    h[12] = 'f'; h[13] = 'm'; h[14] = 't'; h[15] = ' ';
    le32(&h[16], 16);                                  /* fmt chunk size */
    le16(&h[20], 1);                                   /* PCM */
    le16(&h[22], AUDIO_CHANNELS);
    le32(&h[24], AUDIO_RATE);
    le32(&h[28], AUDIO_RATE * AUDIO_CHANNELS * (AUDIO_BITS / 8));  /* byte rate */
    le16(&h[32], (UINT16)(AUDIO_CHANNELS * (AUDIO_BITS / 8)));     /* block align */
    le16(&h[34], AUDIO_BITS);
    /* data sub-chunk */
    h[36] = 'd'; h[37] = 'a'; h[38] = 't'; h[39] = 'a';
    le32(&h[40], payload_bytes);
}

/* ================================================================== */
/* Public API                                                          */
/* ================================================================== */

void audio_capture_init(void)
{
    UINT32 samples = AUDIO_CAPTURE_SECONDS * AUDIO_RATE * AUDIO_CHANNELS;
    UINTN  bytes   = (UINTN)samples * sizeof(INT16);
    UINTN  pages   = (bytes + 4095) / 4096;

    UINT64 pa = pmm_alloc_pages(pages);
    if (!pa) {
        serial_print("[AUDIO-CAP] PMM alloc failed; capture disabled\n");
        return;
    }
    ring = (INT16 *)(UINTN)pa;
    ring_samples = samples;
    write_idx = 0;
    total_written = 0;
    for (UINT32 i = 0; i < ring_samples; i++)
        ring[i] = 0;

    serial_print("[AUDIO-CAP] ring=");
    serial_print_dec((UINT64)bytes / 1024);
    serial_print("KB (");
    serial_print_dec(AUDIO_CAPTURE_SECONDS);
    serial_print("s @ ");
    serial_print_dec(AUDIO_RATE);
    serial_print("Hz)\n");
}

void audio_capture_push(const INT16 *samples, UINT32 frames)
{
    if (!ring) return;
    UINT32 n = frames * AUDIO_CHANNELS;
    for (UINT32 i = 0; i < n; i++) {
        ring[write_idx] = samples[i];
        write_idx++;
        if (write_idx >= ring_samples) write_idx = 0;
    }
    total_written += n;
}

EFI_STATUS audio_capture_dump_wav(void)
{
    if (!ring) {
        serial_print("[AUDIO-CAP] dump: not initialized\n");
        return EFI_NOT_READY;
    }

    /* Linearize the ring: oldest-first.  When the ring hasn't wrapped
     * yet, samples [0..write_idx) are the only valid ones.  Otherwise
     * order is [write_idx..end) + [0..write_idx). */
    BOOLEAN wrapped = (total_written >= ring_samples);
    UINT32  valid_samples = wrapped ? ring_samples : (UINT32)total_written;
    UINT32  payload_bytes = valid_samples * sizeof(INT16);
    UINT32  total_bytes   = WAV_HDR_BYTES + payload_bytes;

    UINTN  pages = (total_bytes + 4095) / 4096;
    UINT64 pa    = pmm_alloc_pages(pages);
    if (!pa) {
        serial_print("[AUDIO-CAP] dump: PMM alloc failed\n");
        return EFI_OUT_OF_RESOURCES;
    }
    UINT8 *out = (UINT8 *)(UINTN)pa;

    build_wav_header(out, payload_bytes);
    if (wrapped) {
        UINT32 tail_samples = ring_samples - write_idx;
        UINT32 tail_bytes   = tail_samples * sizeof(INT16);
        UINT32 head_bytes   = write_idx * sizeof(INT16);
        UINT8 *p = out + WAV_HDR_BYTES;
        for (UINT32 i = 0; i < tail_bytes; i++)
            p[i] = ((const UINT8 *)&ring[write_idx])[i];
        for (UINT32 i = 0; i < head_bytes; i++)
            p[tail_bytes + i] = ((const UINT8 *)&ring[0])[i];
    } else {
        for (UINT32 i = 0; i < payload_bytes; i++)
            out[WAV_HDR_BYTES + i] = ((const UINT8 *)&ring[0])[i];
    }

    EFI_STATUS st = meta_write_file("/AUDIO.WAV", out, total_bytes);
    serial_print("[AUDIO-CAP] dump /AUDIO.WAV ");
    serial_print_dec(total_bytes);
    serial_print(" bytes status=0x");
    serial_print_hex(st);
    serial_print("\n");
    return st;
}

#else  /* DEBUG_MODE == 0 */

void       audio_capture_init(void)                                 { }
void       audio_capture_push(const INT16 *s, UINT32 n)             { (void)s; (void)n; }
EFI_STATUS audio_capture_dump_wav(void)                             { return EFI_UNSUPPORTED; }

#endif
