/*
 * src/host/win/wasapi.c — WASAPI host-audio backend: the Windows twin of host/alsa.c (박스 러너 1 단계 ·
 * DESIGN-WINDOWS-PORT §호스트 백엔드).
 *
 * The same contract as host/alsa.c, which audio.c drives (host/audio.h): a NON-BLOCKING write that takes what fits,
 * a synthetic play position that steers audio.c to keep a cushion queued (REPORT_* below — the same three levels),
 * the DAC start deferred until that cushion is built, and an underrun recovered in place with the one-shot
 * «resync your write_pos» flag.  ALSA's three facts map onto a shared-mode WASAPI stream as:
 *   queued frames  = IAudioClient::GetCurrentPadding (pre-start: everything written)
 *   «buffer full»  = no free frames (bufsize − padding) → 0 bytes taken (ALSA's EAGAIN)
 *   XRUN           = started and padding 0 when the next batch arrives (WASAPI plays silence instead of failing) →
 *                    Stop + Reset, rebuild the cushion, raise the resync flag — what snd_pcm_recover leads to there.
 * The stream is 48 kHz (whatever audio.c asks) S16 stereo with AUTOCONVERTPCM — the shared-mode engine resamples to
 * the device's mix format, as PipeWire/Pulse do behind ALSA's "default".
 *
 * Device: AUDIO_DEVICE (an endpoint id) → Host Audio ▶ Output Device (the machine's, then this computer's) → the default
 * console render endpoint.  host_audio_devices lists the active endpoints (id = the endpoint id string, label = its
 * friendly name).  §audio-in (the microphone): the end of this file.
 *
 * AUDIO_DEVICE=null = ALSA's null PCM: no device, a sink that drains at the stream rate by the clock (pacing and
 * underrun logic run as with a device, nothing is heard).  AUDIO_WAV=<file> = the raw PCM tee (s16le), as host/alsa.c.
 *
 * All calls come from audio.c's worker (and audio_init once): COM is entered multithreaded per calling thread.
 */
#include <efi.h>
#define COBJMACROS
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "guest/sound/audio.h"      /* AUDIO_FRAMES_PER_TICK */
#include "host/audio.h"
#include "tools/debug/config.h"   /* DEBUG_AUDIODBG */
#include "config/setup_cfg.h"       /* audio_out — Host Audio ▶ Output Device */
#include "config/host_cfg.h"

#define FRAME_BYTES 4u              /* S16_LE stereo */
#define REPORT_TARGET_BYTES (AUDIO_FRAMES_PER_TICK * FRAME_BYTES * 3)       /* host/alsa.c — the same steering */
#define REPORT_LOW_BYTES    (AUDIO_FRAMES_PER_TICK * FRAME_BYTES * 1)
#define REPORT_HIGH_BYTES   (AUDIO_FRAMES_PER_TICK * FRAME_BYTES * 7 / 2)

/* the GUIDs (no libuuid dependency) */
static const CLSID OSA_CLSID_MMDeviceEnumerator = { 0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E } };
static const IID   OSA_IID_IMMDeviceEnumerator  = { 0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 } };
static const IID   OSA_IID_IAudioClient         = { 0x1CB9AD4C, 0xDBFA, 0x4C32, { 0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2 } };
static const IID   OSA_IID_IAudioRenderClient   = { 0xF294ACFC, 0x3146, 0x4483, { 0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2 } };
static const PROPERTYKEY OSA_PKEY_FriendlyName  = { { 0xA45C254E, 0xDF1C, 0x4EFD, { 0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0 } }, 14 };

BOOLEAN host_audio_found = TRUE;    /* as host/alsa.c: setup_output reports a real failure */

static IAudioClient       *g_ac;
static IAudioRenderClient *g_rc;
static UINT32 g_buf_frames, g_buf_bytes;
static UINT64 g_written_frames;     /* frames handed over since the last (re)start — host/alsa.c's meaning */
static UINT32 g_target_frames;
static int    g_started, g_xrun_reset;
static UINT64 g_xruns, g_eagains, g_flushes, g_writes;
static FILE  *g_tee;                /* AUDIO_WAV */
static int    g_null;               /* AUDIO_DEVICE=null */
static UINT32 g_rate;
static UINT64 g_null_t0, g_null_qpf; /* null sink: drained frames = (now − start) × rate */
static UINT64 g_null_base;          /* frames queued when it started */
static UINT64 qpc(void) { LARGE_INTEGER t; QueryPerformanceCounter(&t); return (UINT64)t.QuadPart; }
UINT64 host_audio_written_frames(void) { return g_written_frames; }

static void com_enter(void)
{
    static __thread int in;
    if (!in) { CoInitializeEx(NULL, COINIT_MULTITHREADED); in = 1; }
}

static void utf8_of(const WCHAR *w, char *out, int cap)
{
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, out, cap, NULL, NULL)) out[0] = 0;
}

int host_audio_devices(int capture, host_audio_dev_t *out, int max)
{
    com_enter();
    IMMDeviceEnumerator *en = NULL; IMMDeviceCollection *col = NULL;
    int n = 0;
    if (FAILED(CoCreateInstance(&OSA_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &OSA_IID_IMMDeviceEnumerator, (void **)&en)))
        return 0;
    if (SUCCEEDED(IMMDeviceEnumerator_EnumAudioEndpoints(en, capture ? eCapture : eRender, DEVICE_STATE_ACTIVE, &col))) {
        UINT cnt = 0;
        IMMDeviceCollection_GetCount(col, &cnt);
        for (UINT i = 0; i < cnt && n < max; i++) {
            IMMDevice *d = NULL; LPWSTR id = NULL; IPropertyStore *ps = NULL;
            if (FAILED(IMMDeviceCollection_Item(col, i, &d))) continue;
            if (SUCCEEDED(IMMDevice_GetId(d, &id))) {
                utf8_of(id, out[n].id, sizeof out[n].id);
                CoTaskMemFree(id);
                out[n].label[0] = 0;
                if (SUCCEEDED(IMMDevice_OpenPropertyStore(d, STGM_READ, &ps))) {
                    PROPVARIANT v; PropVariantInit(&v);
                    if (SUCCEEDED(IPropertyStore_GetValue(ps, &OSA_PKEY_FriendlyName, &v)) && v.vt == VT_LPWSTR)
                        utf8_of(v.pwszVal, out[n].label, sizeof out[n].label);
                    PropVariantClear(&v);
                    IPropertyStore_Release(ps);
                }
                if (!out[n].label[0]) snprintf(out[n].label, sizeof out[n].label, "%s", out[n].id);
                if (out[n].id[0]) n++;
            }
            IMMDevice_Release(d);
        }
        IMMDeviceCollection_Release(col);
    }
    IMMDeviceEnumerator_Release(en);
    return n;
}

static char g_out_id[64];
static int  g_again;                /* §out-live (host/audio.h) — AUDIO_DEVICE names only the first one */
const char *host_audio_output_id(void) { return g_out_id; }

/* the endpoint: AUDIO_DEVICE → Host Audio (machine, then this computer) → default */
static IMMDevice *open_endpoint(IMMDeviceEnumerator *en)
{
    const setup_cfg_t *c = setup_cfg_get();
    const char *want[3] = { g_again ? NULL : getenv("AUDIO_DEVICE"), c ? c->audio_out : NULL, host_cfg_get()->audio_out };
    for (int t = 0; t < 3; t++) {
        if (!want[t] || !want[t][0] || (t == 2 && want[1] && !strcmp(want[1], want[2]))) continue;
        WCHAR w[256]; IMMDevice *d = NULL;
        if (MultiByteToWideChar(CP_UTF8, 0, want[t], -1, w, 256) && SUCCEEDED(IMMDeviceEnumerator_GetDevice(en, w, &d))) {
            fprintf(stderr, "[wasapi] using %s (%s)\n", want[t], t == 0 ? "AUDIO_DEVICE" : t == 1 ? "Host Audio" : "this computer's Host Audio");
            if (t) snprintf(g_out_id, sizeof g_out_id, "%s", want[t]);
            return d;
        }
        fprintf(stderr, "[wasapi] output device '%s' not here\n", want[t]);
    }
    IMMDevice *d = NULL;
    if (SUCCEEDED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eConsole, &d))) return d;
    return NULL;
}

BOOLEAN host_audio_setup_output(UINT32 sample_rate, UINT8 bits, UINT8 channels)
{
    if (bits != 16 || channels != 2) return FALSE;
    const char *wav = getenv("AUDIO_WAV");
    if (wav && *wav && !g_tee) g_tee = fopen(wav, "wb");
    const char *ad = g_again ? NULL : getenv("AUDIO_DEVICE");
    g_null = 0; g_out_id[0] = 0;
    if (ad && !strcmp(ad, "null")) {
        LARGE_INTEGER f; QueryPerformanceFrequency(&f); g_null_qpf = (UINT64)f.QuadPart;
        g_null = 1; g_rate = sample_rate;
        g_buf_frames = sample_rate / 6; g_buf_bytes = g_buf_frames * FRAME_BYTES;    /* ~2× the 80 ms cushion, like a device */
        g_target_frames = sample_rate * 80 / 1000;
        g_written_frames = 0; g_started = 0; g_again = 1;
        printf("[wasapi] output: null sink (AUDIO_DEVICE=null) %u Hz, ring %u frames%s\n", sample_rate, g_buf_frames, g_tee ? ", PCM tee on" : "");
        fflush(stdout);
        return TRUE;
    }
    com_enter();
    if (g_ac) { IAudioClient_Stop(g_ac); if (g_rc) IAudioRenderClient_Release(g_rc); IAudioClient_Release(g_ac); g_ac = NULL; g_rc = NULL; }
    IMMDeviceEnumerator *en = NULL;
    if (FAILED(CoCreateInstance(&OSA_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &OSA_IID_IMMDeviceEnumerator, (void **)&en))) {
        fprintf(stderr, "[wasapi] no device enumerator\n"); return FALSE;
    }
    IMMDevice *dev = open_endpoint(en);
    g_again = 1;
    IMMDeviceEnumerator_Release(en);
    if (!dev) { fprintf(stderr, "[wasapi] no playback device\n"); return FALSE; }
    HRESULT hr = IMMDevice_Activate(dev, &OSA_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&g_ac);
    IMMDevice_Release(dev);
    if (FAILED(hr)) { fprintf(stderr, "[wasapi] activate failed %08lx\n", (unsigned long)hr); g_ac = NULL; g_out_id[0] = 0; return FALSE; }

    unsigned cushion_ms = 80;                         /* host/alsa.c: AUDIO_LATENCY_MS, ring 2× the cushion */
    const char *lm = getenv("AUDIO_LATENCY_MS");
    if (lm && atoi(lm) > 0) cushion_ms = (unsigned)atoi(lm);
    WAVEFORMATEX wf = { WAVE_FORMAT_PCM, 2, sample_rate, sample_rate * FRAME_BYTES, FRAME_BYTES, 16, 0 };
    hr = IAudioClient_Initialize(g_ac, AUDCLNT_SHAREMODE_SHARED,
                                 AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                 (REFERENCE_TIME)cushion_ms * 2 * 10000, 0, &wf, NULL);
    if (SUCCEEDED(hr)) hr = IAudioClient_GetBufferSize(g_ac, &g_buf_frames);
    if (SUCCEEDED(hr)) hr = IAudioClient_GetService(g_ac, &OSA_IID_IAudioRenderClient, (void **)&g_rc);
    if (FAILED(hr)) {
        fprintf(stderr, "[wasapi] initialize failed %08lx\n", (unsigned long)hr);
        IAudioClient_Release(g_ac); g_ac = NULL; g_rc = NULL; g_out_id[0] = 0;
        return FALSE;
    }
    g_buf_bytes = g_buf_frames * FRAME_BYTES;
    g_target_frames = sample_rate * cushion_ms / 1000;
    if (g_target_frames > g_buf_frames - AUDIO_FRAMES_PER_TICK) g_target_frames = g_buf_frames - AUDIO_FRAMES_PER_TICK;
    g_written_frames = 0; g_started = 0;
    printf("[wasapi] output: %u Hz S16 stereo (shared · autoconvert), ring %u frames, cushion %u ms (%u frames)\n",
           sample_rate, g_buf_frames, cushion_ms, g_target_frames);
    fflush(stdout);
    return TRUE;
}

void host_audio_set_volume(UINT8 vol) { (void)vol; }    /* the guest's own mixer sets the level (host/alsa.c) */
UINT32 host_audio_get_buf_size(void) { return g_buf_bytes; }
void host_audio_start_output(void) { /* deferred: host_audio_write starts once the cushion is built */ }

static UINT32 padding(void)
{
    if (g_null) {
        if (!g_started) return (UINT32)g_written_frames;
        UINT64 drained = (qpc() - g_null_t0) * g_rate / g_null_qpf;
        return g_written_frames > g_null_base + drained ? (UINT32)(g_written_frames - g_null_base - drained) : 0;
    }
    UINT32 p = 0;
    if (g_ac && FAILED(IAudioClient_GetCurrentPadding(g_ac, &p))) p = 0;
    return p;
}
static UINT64 queued_frames(void)
{
    if (!g_started) return g_written_frames;
    UINT64 q = padding();
    return q > g_written_frames ? g_written_frames : q;
}

UINT32 host_audio_get_play_pos(void)
{
    if (!(g_ac || g_null) || !g_buf_bytes) return 0;
    UINT64 q = queued_frames();
    UINT32 db = AUDIO_FRAMES_PER_TICK, report;
    if (q + db < g_target_frames)       report = REPORT_LOW_BYTES;
    else if (q > g_target_frames + db)  report = REPORT_HIGH_BYTES;
    else                                report = REPORT_TARGET_BYTES;
    UINT32 wp = (UINT32)((g_written_frames * FRAME_BYTES) % g_buf_bytes);
    return (UINT32)(((UINT64)wp + g_buf_bytes - report) % g_buf_bytes);
}

static void restart_empty(void)                 /* Stop + Reset: an empty, unstarted stream */
{
    if (!g_null) { IAudioClient_Stop(g_ac); IAudioClient_Reset(g_ac); }
    g_started = 0;
}
static void start_now(void)
{
    if (g_null) { g_null_t0 = qpc(); g_null_base = 0; }
    else IAudioClient_Start(g_ac);
    g_started = 1;
}

UINT32 host_audio_write(const void *data, UINT32 size)
{
    if (!(g_null || (g_ac && g_rc)) || !size) return 0;
    if (!g_null) com_enter();
    UINT32 pad = padding();
    if (g_started && pad == 0) {                /* the DAC ran dry: ALSA's XRUN, recovered the way host/alsa.c does */
        g_xruns++;
        restart_empty();
        g_written_frames = 0;
        g_xrun_reset = 1;
        return 0;
    }
    UINT32 frames = size / FRAME_BYTES, room = g_buf_frames - pad;
    if (frames > room) frames = room;
    if (!frames) { g_eagains++; return 0; }
    if (!g_null) {
        BYTE *p = NULL;
        if (FAILED(IAudioRenderClient_GetBuffer(g_rc, frames, &p))) { g_eagains++; return 0; }
        memcpy(p, data, (size_t)frames * FRAME_BYTES);
        IAudioRenderClient_ReleaseBuffer(g_rc, frames, 0);
    }
    if (g_tee) fwrite(data, FRAME_BYTES, frames, g_tee);
    g_written_frames += frames;
    if (!g_started && g_written_frames >= g_target_frames) start_now();   /* deferred start, once the cushion is there */
    g_writes++;
    static int diag = -1;                       /* AUDIO_DIAG=1: pacing health every 500 writes (host/alsa.c's [alsa-diag]) */
    if (diag < 0) diag = getenv("AUDIO_DIAG") != NULL;
    if (diag && g_writes % 500 == 0)
        fprintf(stderr, "[wasapi-diag] writes=%llu xrun=%llu eagain=%llu flush=%llu q=%llu/%u\n", (unsigned long long)g_writes,
                (unsigned long long)g_xruns, (unsigned long long)g_eagains, (unsigned long long)g_flushes,
                (unsigned long long)queued_frames(), g_target_frames);
    return frames * FRAME_BYTES;
}

int host_audio_consume_xrun_reset(void) { int r = g_xrun_reset; g_xrun_reset = 0; return r; }

UINT32 host_audio_flush_silence(UINT32 lead_bytes)
{
    g_flushes++;
    if (g_ac || g_null) restart_empty();
    g_written_frames = lead_bytes / FRAME_BYTES;
    return lead_bytes;
}

#if DEBUG_AUDIODBG
void host_audio_get_diag(host_audio_diag_t *out)
{
    out->written_frames = g_written_frames; out->started = (UINT32)g_started;
    out->target_frames = g_target_frames;   out->buf_frames = g_buf_frames;
    out->xruns = g_xruns; out->eagains = g_eagains; out->flushes = g_flushes; out->writes = g_writes;
    out->pcm_state = g_ac ? (g_started ? 3 : 2) : -1;   /* ALSA's RUNNING / PREPARED numbering */
    out->pcm_avail = g_ac ? (INT64)(g_buf_frames - padding()) : 0;
    out->pcm_delay = g_ac ? (INT64)padding() : 0;
}
#endif

/* ==================================================================== */
/* §audio-in — host sound input, one stream per card input jack          */
/* ==================================================================== *
 * The twin of host/alsa.c's §audio-in, with the device layer on WASAPI capture: the same per-jack single-producer /
 * single-consumer ring, the same «opened only while the guest records, closed ~1.5 s after its last want», the same
 * cushion / lag trim on the consumer side (keep the two in step).  A device = a capture endpoint id; "default" = the
 * default console capture endpoint.  Shared mode, AUTOCONVERTPCM to 48 kHz S16 stereo. */
#include "tools/tsc.h"
#include <pthread.h>

static const IID OSA_IID_IAudioCaptureClient = { 0xC8ADBD64, 0xE71E, 0x48A0, { 0xA4, 0xDE, 0x18, 0x5C, 0x39, 0x5C, 0xD3, 0x17 } };

#define IN_RING_FRAMES  16384u
#define IN_CUSHION      (HOST_AUDIO_IN_RATE * 30u / 1000u)
#define IN_MAX_LAG      (HOST_AUDIO_IN_RATE * 90u / 1000u)
#define IN_IDLE_US      1500000ull
#define IN_MAXDEV       HOST_IN_JACKS
#define IN_EV_MAX       8

static const char *const in_jack_name[HOST_IN_JACKS] = { "Mic In", "Line In" };

typedef struct {
    INT16   ring[IN_RING_FRAMES * 2];
    UINT32  w, r;
    UINT64  want_tsc;
    int     reset, primed;
    char    cfg[96];
    int     dev, failed;
    UINT64  unders, drops, trims;
    struct { char kind; UINT32 avail; UINT64 tsc; } ev[IN_EV_MAX];
    UINT32  nev;
} in_jack_t;

typedef struct {
    IAudioClient        *ac;
    IAudioCaptureClient *cc;
    char                 id[96];
    int                  refs;
    UINT64               open_tsc;
} in_dev_t;

static in_jack_t g_in_jack[HOST_IN_JACKS] = { { .cfg = "auto", .dev = -1 }, { .cfg = "none", .dev = -1 } };
static in_dev_t  g_in_dev[IN_MAXDEV];
static pthread_mutex_t g_in_cfg_mtx = PTHREAD_MUTEX_INITIALIZER;
static int g_in_thread_up;

void host_audio_in_config(int jack, const char *dev)
{
    if (jack < 0 || jack >= HOST_IN_JACKS) return;
    pthread_mutex_lock(&g_in_cfg_mtx);
    snprintf(g_in_jack[jack].cfg, sizeof g_in_jack[jack].cfg, "%s", dev && *dev ? dev : "none");
    if (jack == HOST_IN_LINE && !strcmp(g_in_jack[jack].cfg, "auto"))
        snprintf(g_in_jack[jack].cfg, sizeof g_in_jack[jack].cfg, "none");
    pthread_mutex_unlock(&g_in_cfg_mtx);
}

BOOLEAN host_audio_in_plugged(int jack)
{
    if (jack < 0 || jack >= HOST_IN_JACKS) return FALSE;
    if (jack == HOST_IN_LINE) { const char *e = getenv("AUDIO_LINE_IN_DEVICE"); if (e && *e) return TRUE; }
    return strcmp(g_in_jack[jack].cfg, "none") != 0;
}

static void in_ev(in_jack_t *jk, char kind, UINT32 avail)
{
    UINT32 n = __atomic_load_n(&jk->nev, __ATOMIC_ACQUIRE);
    if (n < IN_EV_MAX) {
        jk->ev[n].kind = kind; jk->ev[n].avail = avail; jk->ev[n].tsc = tsc_rdtsc();
        __atomic_store_n(&jk->nev, n + 1, __ATOMIC_RELEASE);
    }
}

static int g_in_rescan;
void host_audio_in_rescan(void) { __atomic_store_n(&g_in_rescan, 1, __ATOMIC_RELEASE); }

static int in_wanted(int j)
{
    UINT64 t = __atomic_load_n(&g_in_jack[j].want_tsc, __ATOMIC_ACQUIRE);
    return t && tsc_per_us && tsc_to_us(tsc_rdtsc() - t) < IN_IDLE_US;
}

static int in_candidates(int j, char cand[][96], int max, int *off)
{
    int n = 0;
    *off = 0;
    #define CAND(s) do { if (n < max) snprintf(cand[n++], 96, "%s", (s)); } while (0)
    char cfg[96];
    pthread_mutex_lock(&g_in_cfg_mtx);
    snprintf(cfg, sizeof cfg, "%s", g_in_jack[j].cfg);
    pthread_mutex_unlock(&g_in_cfg_mtx);
    if (j == HOST_IN_LINE) {
        const char *e = getenv("AUDIO_LINE_IN_DEVICE");
        if (e && *e) { CAND(e); return n; }
        if (!strcmp(cfg, "none")) { *off = 1; return 0; }
        CAND(cfg);
        return n;
    }
    const char *e = getenv("AUDIO_IN_DEVICE");
    if (e && *e) { CAND(e); return n; }
    if (!strcmp(cfg, "none")) { *off = 1; return 0; }
    if (strcmp(cfg, "auto")) CAND(cfg);
    const setup_cfg_t *c = setup_cfg_get();
    const char *mic[2] = { c ? c->audio_in : "", host_cfg_get()->audio_in };
    for (int t = 0; t < 2; t++) {
        if (!mic[t][0] || (t == 1 && !strcmp(mic[t], mic[0]))) continue;
        if (!strcmp(mic[t], "none")) { if (!n) *off = 1; return n; }
        CAND(mic[t]);
        break;
    }
    CAND("default");
    host_audio_dev_t ad[8];
    int na = host_audio_devices(1, ad, 8);
    for (int i = 0; i < na; i++) CAND(ad[i].id);
    #undef CAND
    return n;
}

/* one capture endpoint, started: "default" or an endpoint id.  0 = ok */
static int in_open(const char *id, in_dev_t *dv)
{
    IMMDeviceEnumerator *en = NULL; IMMDevice *d = NULL;
    if (FAILED(CoCreateInstance(&OSA_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &OSA_IID_IMMDeviceEnumerator, (void **)&en)))
        return -1;
    HRESULT hr;
    if (!strcmp(id, "default")) hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eCapture, eConsole, &d);
    else {
        WCHAR w[256];
        hr = MultiByteToWideChar(CP_UTF8, 0, id, -1, w, 256) ? IMMDeviceEnumerator_GetDevice(en, w, &d) : E_FAIL;
    }
    IMMDeviceEnumerator_Release(en);
    if (FAILED(hr)) return -1;
    hr = IMMDevice_Activate(d, &OSA_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&dv->ac);
    IMMDevice_Release(d);
    if (FAILED(hr)) return -1;
    WAVEFORMATEX wf = { WAVE_FORMAT_PCM, 2, HOST_AUDIO_IN_RATE, HOST_AUDIO_IN_RATE * FRAME_BYTES, FRAME_BYTES, 16, 0 };
    hr = IAudioClient_Initialize(dv->ac, AUDCLNT_SHAREMODE_SHARED,
                                 AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                 100 * 10000, 0, &wf, NULL);
    if (SUCCEEDED(hr)) hr = IAudioClient_GetService(dv->ac, &OSA_IID_IAudioCaptureClient, (void **)&dv->cc);
    if (SUCCEEDED(hr)) hr = IAudioClient_Start(dv->ac);
    if (FAILED(hr)) {
        if (dv->cc) IAudioCaptureClient_Release(dv->cc);
        IAudioClient_Release(dv->ac);
        dv->ac = NULL; dv->cc = NULL;
        return -1;
    }
    return 0;
}

static void in_attach(int j)
{
    in_jack_t *jk = &g_in_jack[j];
    char cand[16][96];
    int off, n = in_candidates(j, cand, 16, &off);
    for (int k = 0; k < n; k++) {
        for (int d = 0; d < IN_MAXDEV; d++)
            if (g_in_dev[d].ac && !strcmp(g_in_dev[d].id, cand[k])) {
                g_in_dev[d].refs++;
                jk->dev = d;
                __atomic_store_n(&jk->nev, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&jk->reset, 1, __ATOMIC_RELEASE);
                fprintf(stderr, "[wasapi-in] %s: %s (shared)\n", in_jack_name[j], cand[k]);
                return;
            }
        int d = 0;
        while (d < IN_MAXDEV && g_in_dev[d].ac) d++;
        if (d == IN_MAXDEV) break;
        if (in_open(cand[k], &g_in_dev[d]) != 0) {
            fprintf(stderr, "[wasapi-in] %s: '%s' not here\n", in_jack_name[j], cand[k]);
            continue;
        }
        snprintf(g_in_dev[d].id, sizeof g_in_dev[d].id, "%s", cand[k]);
        g_in_dev[d].refs = 1;
        g_in_dev[d].open_tsc = tsc_rdtsc();
        jk->dev = d;
        __atomic_store_n(&jk->nev, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&jk->reset, 1, __ATOMIC_RELEASE);
        fprintf(stderr, "[wasapi-in] %s: using %s — %u Hz S16 stereo (shared · autoconvert)\n",
                in_jack_name[j], cand[k], HOST_AUDIO_IN_RATE);
        return;
    }
    jk->failed = 1;
    fprintf(stderr, "[wasapi-in] %s: %s — the guest records silence there\n", in_jack_name[j],
            off ? "(none)" : "no input device");
}

static void in_detach(int j)
{
    in_jack_t *jk = &g_in_jack[j];
    in_dev_t *dv = &g_in_dev[jk->dev];
    __atomic_store_n(&jk->reset, 1, __ATOMIC_RELEASE);
    for (UINT32 i = 0; i < __atomic_load_n(&jk->nev, __ATOMIC_ACQUIRE); i++)
        fprintf(stderr, "[wasapi-in]   %s %s at %llu ms after open (had %u frames)\n", in_jack_name[j],
                jk->ev[i].kind == 'u' ? "underrun" : "trim",
                (unsigned long long)tsc_to_us(jk->ev[i].tsc - dv->open_tsc) / 1000ull, jk->ev[i].avail);
    fprintf(stderr, "[wasapi-in] %s: guest stopped recording (underruns %llu · ring-full %llu · trims %llu)\n",
            in_jack_name[j], (unsigned long long)jk->unders, (unsigned long long)jk->drops, (unsigned long long)jk->trims);
    jk->dev = -1;
    if (--dv->refs == 0) {
        IAudioClient_Stop(dv->ac);
        IAudioCaptureClient_Release(dv->cc);
        IAudioClient_Release(dv->ac);
        dv->ac = NULL; dv->cc = NULL;
        fprintf(stderr, "[wasapi-in] %s closed\n", dv->id);
    }
}

static void in_push(in_jack_t *jk, const INT16 *src, UINT32 frames)
{
    UINT32 w  = jk->w;
    UINT32 rd = __atomic_load_n(&jk->r, __ATOMIC_ACQUIRE);
    UINT32 room = IN_RING_FRAMES - (w - rd);
    UINT32 n = frames < room ? frames : room;
    if (n < frames) jk->drops++;
    for (UINT32 i = 0; i < n; i++) {
        UINT32 k = (w + i) % IN_RING_FRAMES;
        jk->ring[k * 2]     = src ? src[i * 2] : 0;          /* NULL = a silent packet */
        jk->ring[k * 2 + 1] = src ? src[i * 2 + 1] : 0;
    }
    __atomic_store_n(&jk->w, w + n, __ATOMIC_RELEASE);
}

static void *in_thread(void *arg)
{
    (void)arg;
    com_enter();
    for (;;) {
        if (__atomic_exchange_n(&g_in_rescan, 0, __ATOMIC_ACQ_REL))      /* as host/alsa.c */
            for (int j = 0; j < HOST_IN_JACKS; j++) {
                if (g_in_jack[j].dev >= 0) in_detach(j);
                g_in_jack[j].failed = 0;
            }
        for (int j = 0; j < HOST_IN_JACKS; j++) {
            in_jack_t *jk = &g_in_jack[j];
            if (in_wanted(j)) { if (jk->dev < 0 && !jk->failed) in_attach(j); }
            else { if (jk->dev >= 0) in_detach(j); jk->failed = 0; }
        }
        int open = 0;
        for (int d = 0; d < IN_MAXDEV; d++) {
            if (!g_in_dev[d].ac) continue;
            open = 1;
            UINT32 pk = 0;
            while (SUCCEEDED(IAudioCaptureClient_GetNextPacketSize(g_in_dev[d].cc, &pk)) && pk) {
                BYTE *data = NULL; UINT32 fr = 0; DWORD fl = 0;
                if (FAILED(IAudioCaptureClient_GetBuffer(g_in_dev[d].cc, &data, &fr, &fl, NULL, NULL))) break;
                for (int j = 0; j < HOST_IN_JACKS; j++)
                    if (g_in_jack[j].dev == d)
                        in_push(&g_in_jack[j], (fl & AUDCLNT_BUFFERFLAGS_SILENT) ? NULL : (const INT16 *)data, fr);
                IAudioCaptureClient_ReleaseBuffer(g_in_dev[d].cc, fr);
            }
        }
        Sleep(open ? 4 : 20);
    }
    return NULL;
}

void host_audio_in_init(void)
{
    if (g_in_thread_up) return;
    pthread_t th;
    if (pthread_create(&th, NULL, in_thread, NULL) == 0) { pthread_detach(th); g_in_thread_up = 1; }
}

void host_audio_in_want(int jack)
{
    if (jack < 0 || jack >= HOST_IN_JACKS) return;
    __atomic_store_n(&g_in_jack[jack].want_tsc, tsc_rdtsc(), __ATOMIC_RELEASE);
}

static UINT32 in_avail(in_jack_t *jk)
{
    UINT32 w = __atomic_load_n(&jk->w, __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&jk->reset, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&jk->reset, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&jk->r, w, __ATOMIC_RELEASE);
        jk->primed = 0;
    }
    return w - jk->r;
}

UINT32 host_audio_in_read(int jack, INT16 *lr, UINT32 frames)
{
    if (jack < 0 || jack >= HOST_IN_JACKS) return 0;
    in_jack_t *jk = &g_in_jack[jack];
    UINT32 avail = in_avail(jk);
    if (!jk->primed) {
        if (avail < IN_CUSHION) return 0;
        jk->primed = 1;
    }
    if (avail > IN_MAX_LAG) {
        in_ev(jk, 't', avail);
        __atomic_store_n(&jk->r, jk->r + (avail - IN_CUSHION), __ATOMIC_RELEASE);
        avail = IN_CUSHION;
        jk->trims++;
    }
    UINT32 n = frames < avail ? frames : avail;
    UINT32 r = jk->r;
    for (UINT32 i = 0; i < n; i++) {
        UINT32 k = (r + i) % IN_RING_FRAMES;
        lr[i * 2]     = jk->ring[k * 2];
        lr[i * 2 + 1] = jk->ring[k * 2 + 1];
    }
    __atomic_store_n(&jk->r, r + n, __ATOMIC_RELEASE);
    if (n < frames) {
        in_ev(jk, 'u', avail);
        jk->primed = 0;
        jk->unders++;
    }
    return n;
}

/* §usb-pass — Windows itself moves this computer's sound off a device that goes to the guest (as if it were unplugged). */
int host_audio_output_card(void) { return -1; }
