/*
 * cdda.c — CD-DA playback into the shared host audio mixer.
 *
 * One stream at a time.  ATAPI PLAY_AUDIO_(MSF|10) sets start/end and
 * fetches the first raw 2352-byte frame; the mixer's 4 ms tick pulls
 * the next chunk via the registered render callback.  Resample is
 * fixed-point 44.1 kHz → 48 kHz with no interpolation — adequate for
 * the kinds of BGM 1990s games shipped on CDDA tracks; finer fidelity
 * is a separate concern.
 */

#include "cdda.h"
#include "sb16.h"
#include "ct5880.h"
#include "audio.h"
#include "tools/serial.h"
#include "lock.h"
#include "tools/snapshot.h"
#include "guest/disk/ata.h"
#include <pthread.h>
#include <math.h>
#include "guest/disk/disk_internal.h"   /* §disk-async — 미리 읽기 */

/* Cluster B per-device locking (docs/device/DESIGN-DEVICE-LOCKING.md).  cdda state is
 * cross-thread: the audio worker (cdda_render pulls frames + advances position)
 * vs the BSP (guest ATAPI PLAY/PAUSE/STOP → cdda_play/pause/stop; media eject →
 * cdda_detach_backend).  Standalone leaf mutex — cdda calls no other device
 * lock (read_raw does disk I/O but takes no cdda/device lock, and ATA is
 * BSP-only lockless, so no cycle).  cdda_render holds it ACROSS read_raw so an
 * eject waits for an in-flight render to finish before the backend is freed —
 * that closes the use-after-free.  read_raw here is an image-file read (fast);
 * the only lock contender is rare BSP CD control.  The lock_t arg is vestigial. */
static pthread_mutex_t cdda_mtx = PTHREAD_MUTEX_INITIALIZER;
#undef lock_acquire
#undef lock_release
#define lock_acquire(lkp) do { (void)(lkp); pthread_mutex_lock(&cdda_mtx); } while (0)
#define lock_release(lkp) do { (void)(lkp); pthread_mutex_unlock(&cdda_mtx); } while (0)

/* ================================================================== */
/* State                                                                */
/* ================================================================== */

static struct {
    BOOLEAN       inited;
    BOOLEAN       playing;
    BOOLEAN       paused;
    /* Set when playback runs off the end of the requested range on its own
     * (NOT on stop/eject).  READ SUB-CHANNEL must then report audio status
     * 0x13 "play operation successfully completed" until the next play —
     * that transition is how MCI CDAudio learns a track finished and starts
     * the next one.  Without it we fell straight back to 0x15 ("no current
     * audio status") and a BGM track could never hand over. */
    BOOLEAN       completed;
    cd_backend_t *cd;
    UINT32        start_lba;
    UINT32        end_lba;     /* exclusive */
    UINT32        cur_lba;
    UINT8         frame[2352]; /* current raw frame */
    UINT32        sample_pos;  /* 0..587 — stereo sample index in `frame` */
    UINT32        resample_acc;/* fixed-point fraction */
    /* Output ports from mode page 0E (cdda_set_output): disc channels feeding
     * port 0/1 and that port's gain from 86Box's volume table. */
    UINT8         chsel[2];
    double        gain[2];
} cdda;

#define CDDA_SAMPLES_PER_FRAME 588   /* 2352 / 4 */
/* Resample step in fixed-point 16.16: 44100/48000 * 65536 ≈ 60211. */
#define CDDA_RESAMPLE_STEP     60211U

/* ================================================================== */
/* Render callback (mixer side, 48 kHz stereo INT16)                   */
/* ================================================================== */

/* ★§disk-async — 미리 읽기.  재생 위치 앞을 32 프레임(≈0.43 초) 덩어리로 두 칸 번갈아 작업자가 읽는다 — 오디오
 *   스레드가 13 ms 마다 이미지를 동기로 읽으면 페이지 캐시 미스 한 번이 곧 끊김이다.  칸을 꺼낼 때 LBA 를 대조한다.
 *   전부 cdda_mtx 아래.  백엔드를 떼기 전에 걸린 읽기를 끝낸다 (작업자가 풀린 백엔드를 부르지 않게). */
#define CDDA_RA_FRAMES 32u
#define CDDA_FRAME_BYTES 2352u
static UINT8         cdda_ra_buf[2][CDDA_RA_FRAMES * CDDA_FRAME_BYTES] __attribute__((aligned(512)));
static disk_io_req_t cdda_ra_req[2];
static BOOLEAN       cdda_ra_on[2];

static void cdda_ra_drop(void)
{
    for (UINT8 b = 0; b < 2u; b++)
        if (cdda_ra_on[b]) { disk_io_wait(&cdda_ra_req[b]); cdda_ra_on[b] = FALSE; }
}
static BOOLEAN cdda_ra_has(UINT8 b, UINT32 lba)
{
    return cdda_ra_on[b] && cdda_ra_req[b].cd == (void *)cdda.cd &&
           lba >= cdda_ra_req[b].lba && lba < cdda_ra_req[b].lba + cdda_ra_req[b].count;
}
static void cdda_ra_submit(UINT8 b, UINT32 lba)
{
    if (lba >= cdda.end_lba || !cdda.cd) return;
    UINT32 n = cdda.end_lba - lba;
    if (n > CDDA_RA_FRAMES) n = CDDA_RA_FRAMES;
    if (cdda_ra_on[b]) { disk_io_wait(&cdda_ra_req[b]); cdda_ra_on[b] = FALSE; }
    cdda_ra_req[b].cd = cdda.cd; cdda_ra_req[b].cd_raw = TRUE; cdda_ra_req[b].disk = NULL;
    cdda_ra_req[b].lba = lba; cdda_ra_req[b].count = n; cdda_ra_req[b].buf = cdda_ra_buf[b]; cdda_ra_req[b].is_write = FALSE;
    disk_io_submit(&cdda_ra_req[b]);
    cdda_ra_on[b] = TRUE;
    { static BOOLEAN noted;   /* 경로가 실제로 쓰였다는 한 줄 (최초 1회) */
      if (!noted) { noted = TRUE; serial_printf("[disk-async] CDDA 미리 읽기 첫 덩어리 lba=%u n=%u\n", (UINT64)lba, (UINT64)n); } }
}
/* §cd-live — this computer's own drive: it may be spinning up.  The audio thread never waits for it — the song starts, or
 * goes on, when the frames are there.  1 = the frame · 0 = it cannot be read · 2 = not yet. */
static int cdda_ra_take_real(UINT32 lba)
{
    for (UINT8 b = 0; b < 2u; b++) {
        if (!cdda_ra_has(b, lba)) continue;
        if (!disk_io_done(&cdda_ra_req[b])) return 2;
        if (EFI_ERROR(cdda_ra_req[b].st)) { cdda_ra_on[b] = FALSE; return 0; }
        __builtin_memcpy(cdda.frame, cdda_ra_buf[b] + (UINTN)(lba - cdda_ra_req[b].lba) * CDDA_FRAME_BYTES, CDDA_FRAME_BYTES);
        const UINT32 next = cdda_ra_req[b].lba + cdda_ra_req[b].count;
        const UINT8 o = (UINT8)(b ^ 1u);
        if (!cdda_ra_has(o, next) && (!cdda_ra_on[o] || disk_io_done(&cdda_ra_req[o]))) cdda_ra_submit(o, next);
        return 1;
    }
    for (UINT8 b = 0; b < 2u; b++) if (cdda_ra_on[b] && !disk_io_done(&cdda_ra_req[b])) return 2;
    cdda_ra_submit(0, lba);
    return 2;
}
static BOOLEAN cdda_ra_take_now(UINT32 lba)
{
    if (!cdda_ra_has(0, lba)) return FALSE;
    disk_io_wait(&cdda_ra_req[0]);
    if (EFI_ERROR(cdda_ra_req[0].st)) { cdda_ra_on[0] = FALSE; return FALSE; }
    __builtin_memcpy(cdda.frame, cdda_ra_buf[0] + (UINTN)(lba - cdda_ra_req[0].lba) * CDDA_FRAME_BYTES, CDDA_FRAME_BYTES);
    return TRUE;
}
/* 받아 둔 프레임을 cdda.frame 으로.  없으면 FALSE (부른 쪽이 동기로). */
static BOOLEAN cdda_ra_take(UINT32 lba)
{
    for (UINT8 b = 0; b < 2u; b++) {
        if (!cdda_ra_has(b, lba)) continue;
        if (!disk_io_done(&cdda_ra_req[b])) disk_io_wait(&cdda_ra_req[b]);   /* 보통 이미 끝났다 */
        if (EFI_ERROR(cdda_ra_req[b].st)) { cdda_ra_on[b] = FALSE; return FALSE; }
        __builtin_memcpy(cdda.frame, cdda_ra_buf[b] + (UINTN)(lba - cdda_ra_req[b].lba) * CDDA_FRAME_BYTES, CDDA_FRAME_BYTES);
        {   UINT32 next = cdda_ra_req[b].lba + cdda_ra_req[b].count;      /* 이 칸을 쓰기 시작했으면 다음 칸을 건다 */
            UINT8 o = (UINT8)(b ^ 1u);
            if (lba == cdda_ra_req[b].lba && !cdda_ra_has(o, next)) cdda_ra_submit(o, next); }
        return TRUE;
    }
    cdda_ra_submit(0, lba);                              /* 처음이거나 건너뛰었다 — 여기서부터 다시 */
    cdda_ra_submit(1, lba + CDDA_RA_FRAMES);
    return cdda_ra_take_now(lba);
}

/* 1 = loaded · 0 = the end, or it cannot be read · 2 = the drive is not there yet */
static int load_next_frame(void)
{
    if (cdda.cur_lba >= cdda.end_lba) return FALSE;
    if (!cdda.cd || !cdda.cd->read_raw) return FALSE;
    if (cdda.cd->real) {
        const int r = cdda_ra_take_real(cdda.cur_lba);
        if (r != 1) return r;
    } else if (!cdda_ra_take(cdda.cur_lba) &&
        EFI_ERROR(cdda.cd->read_raw(cdda.cd, cdda.cur_lba, 1, cdda.frame)))
        return FALSE;
    cdda.cur_lba++;
    cdda.sample_pos = 0;
    return TRUE;
}

static void cdda_render(void *ctx, INT16 *buf, UINT32 frames)
{
    (void)ctx;
    lock_t lk;
    lock_acquire(&lk);

    if (!cdda.playing || cdda.paused || !cdda.cd) {
        lock_release(&lk);
        for (UINT32 i = 0; i < frames * 2; i++) buf[i] = 0;
        sb16_rec_tap_push(SB_TAP_CD, NULL, frames);   /* §rec-tap — the CD input is silent */
        return;
    }
    /* §rec-tap — what reaches the card's CD input (after the drive's page 0E, before the
     * card's CD volume): the input mixer can record it.  MAX_FRAMES in audio.c is 256. */
    INT16 tap[256 * 2];
    if (frames > 256) frames = 256;

    UINT32 mix[2];
    if (ct5880_has_cd()) ct5880_cd_gain_q16(mix);   /* §ct5880 — the board's CD_IN, through the codec */
    else sb16_cd_gain_q16(mix);      /* the card's mixer, after the drive's page 0E */

    UINT32 i = 0;
    while (i < frames) {
        if (cdda.sample_pos >= CDDA_SAMPLES_PER_FRAME) {
            const int got = load_next_frame();
            if (got != 1) {   /* held under cdda_mtx: cd can't be freed mid-read */
                /* Ran to the end of the range = completed; a read failure
                 * short of it is not (that leaves "no current audio status",
                 * as before — MMC's 0x14 "stopped due to error" is a separate
                 * case we don't distinguish yet). */
                if (got == 0) {
                    /* §cd-live — past a session's last track the disc has nothing to play: that is the end too */
                    if (cdda.cur_lba >= cdda.end_lba || (cdda.cd->real && cd_track_at(cdda.cd, cdda.cur_lba, NULL) < 0))
                        cdda.completed = TRUE;
                    cdda.playing = FALSE;
                }
                lock_release(&lk);
                while (i < frames) {
                    buf[i * 2 + 0] = tap[i * 2 + 0] = 0;
                    buf[i * 2 + 1] = tap[i * 2 + 1] = 0;
                    i++;
                }
                sb16_rec_tap_push(SB_TAP_CD, tap, frames);
                return;
            }
        }

        UINT8 *p = &cdda.frame[cdda.sample_pos * 4];
        INT16 in[2] = { (INT16)((UINT16)p[0] | ((UINT16)p[1] << 8)),
                        (INT16)((UINT16)p[2] | ((UINT16)p[3] << 8)) };
        /* Page 0E port mixing — 86Box sound_cd_thread: each port sums the
         * disc channels its select names, then takes its volume.  The
         * power-on setting (1, 255, 2, 255) is an exact pass-through. */
        for (UINT8 port = 0; port < 2; port++) {
            double v = 0.0;
            if (cdda.gain[port] != 0.0 && cdda.chsel[port] != 0) {
                if (cdda.chsel[port] & 1) v += (double)in[0];
                if (cdda.chsel[port] & 2) v += (double)in[1];
                v *= cdda.gain[port];
            }
            {   INT32 t = (INT32)trunc(v);
                tap[i * 2 + port] = (INT16)(t > 32767 ? 32767 : t < -32768 ? -32768 : t); }
            v = v * (double)mix[port] / 65536.0;
            INT32 o = (INT32)trunc(v);
            if (o >  32767) o =  32767;
            if (o < -32768) o = -32768;
            buf[i * 2 + port] = (INT16)o;
        }
        i++;

        /* Advance source position by 44100/48000 samples per output
         * sample.  Fixed-point 16.16 keeps the leftover phase across
         * ticks so we don't drop samples on tick boundaries. */
        cdda.resample_acc += CDDA_RESAMPLE_STEP;
        cdda.sample_pos   += cdda.resample_acc >> 16;
        cdda.resample_acc &= 0xFFFFU;
    }

    lock_release(&lk);
    sb16_rec_tap_push(SB_TAP_CD, tap, frames);
}

/* ================================================================== */
/* Public API                                                          */
/* ================================================================== */

/* 86Box sound.c cd_audio_volume_lut: 255 = unity, 0 = mute, between a
 * 20·ln(v/256) curve over 48.
 * ★One deliberate departure: below v = 23 that curve goes NEGATIVE, so the
 * reference plays the lowest settings phase-inverted and LOUDER again (v = 1
 * comes out at -1.3x).  A volume knob turned down must not get loud; the
 * curve is floored at mute there instead. */
static double cdda_volume_gain(UINT8 vol)
{
    if (vol == 255) return 1.0;
    if (vol == 0)   return 0.0;
    double g = (48.0 + (20.0 * log((double)vol / 256.0))) / 48.0;
    return g > 0.0 ? g : 0.0;
}

void cdda_set_output(UINT8 chsel0, UINT8 vol0, UINT8 chsel1, UINT8 vol1)
{
    lock_t lk;
    if (cdda.inited)   /* the guest's MODE SELECT page 0E — rare, worth a line */
        serial_printf("[cdda] page 0E: port0 ch=%d vol=%d · port1 ch=%d vol=%d\n",
                      (UINT64)chsel0, (UINT64)vol0, (UINT64)chsel1, (UINT64)vol1);
    lock_acquire(&lk);
    cdda.chsel[0] = chsel0;
    cdda.chsel[1] = chsel1;
    cdda.gain[0]  = cdda_volume_gain(vol0);
    cdda.gain[1]  = cdda_volume_gain(vol1);
    lock_release(&lk);
}

void cdda_init(void)
{
    if (cdda.inited) return;
    cdda_set_output(1, 255, 2, 255);   /* page 0E power-on default */
    /* CD-DA tracks are mastered at headroom-typical levels; unity gain
     * is the right reference.  Re-tune if a specific BGM-heavy title
     * needs different balance. */
    audio_register_source(cdda_render, NULL, AUDIO_GAIN_UNITY);
    cdda_snap_register();   /* §cdda-snap — once, guarded by `inited` above */
    cdda.inited = TRUE;
}

BOOLEAN cdda_play(cd_backend_t *cd, UINT32 start_lba, UINT32 end_lba)
{
    if (!cd || !cd->read_raw) return FALSE;
    if (end_lba <= start_lba) return FALSE;

    lock_t lk;
    lock_acquire(&lk);
    cdda.cd        = cd;
    cdda.start_lba = start_lba;
    cdda.end_lba   = end_lba;
    cdda.cur_lba   = start_lba;
    cdda.sample_pos    = CDDA_SAMPLES_PER_FRAME;  /* force load on first render */
    cdda.resample_acc  = 0;
    cdda.paused        = FALSE;
    cdda.completed     = FALSE;   /* a new play supersedes the previous verdict */
    cdda.playing       = TRUE;
    lock_release(&lk);

    serial_printf("[cdda] play %u..%u\n",
                  (UINT64)start_lba, (UINT64)end_lba);
    return TRUE;
}

void cdda_pause(BOOLEAN paused)
{
    lock_t lk;
    lock_acquire(&lk);
    if (cdda.playing)
        cdda.paused = paused;
    lock_release(&lk);
}

void cdda_stop(void)
{
    lock_t lk;
    lock_acquire(&lk);
    cdda.playing   = FALSE;
    cdda.paused    = FALSE;
    cdda.completed = FALSE;   /* 86Box cdrom_stop: PLAYING_COMPLETED -> STOPPED */
    lock_release(&lk);
}

/* Media eject/swap: detach `old` before cd_backend_destroy(old) frees it.
 * Under the lock so it (a) is atomic vs cdda_play/stop, and (b) waits for any
 * in-flight cdda_render (which holds cdda_mtx across read_raw) to finish —
 * after this returns, no render references `old` (cd is cleared → future
 * renders gate out), so the caller may safely destroy it.  Closes the UAF. */
void cdda_detach_backend(cd_backend_t *old)
{
    if (!old) return;
    lock_t lk;
    lock_acquire(&lk);
    cdda_ra_drop();   /* §disk-async — 작업자가 `old` 를 부르는 중일 수 있다 */
    if (cdda.cd == old) {
        cdda.playing   = FALSE;
        cdda.paused    = FALSE;
        cdda.completed = FALSE;   /* the disc left: 86Box cd_status = EMPTY */
        cdda.cd        = NULL;
    }
    lock_release(&lk);
}

UINT32 cdda_current_lba(void)
{
    lock_t lk; lock_acquire(&lk);
    UINT32 v = cdda.cur_lba;
    lock_release(&lk);
    return v;
}

BOOLEAN cdda_is_playing(void)
{
    lock_t lk; lock_acquire(&lk);
    BOOLEAN v = cdda.playing;
    lock_release(&lk);
    return v;
}

BOOLEAN cdda_is_paused(void)
{
    lock_t lk; lock_acquire(&lk);
    BOOLEAN v = cdda.paused;
    lock_release(&lk);
    return v;
}

BOOLEAN cdda_play_completed(void)
{
    lock_t lk; lock_acquire(&lk);
    BOOLEAN v = cdda.completed;
    lock_release(&lk);
    return v;
}

cd_backend_t *cdda_current_backend(void)
{
    lock_t lk; lock_acquire(&lk);
    cd_backend_t *v = cdda.playing ? cdda.cd : NULL;
    lock_release(&lk);
    return v;
}

/* ================================================================== */
/* §cdda-snap — CD-DA play state as a snapshot module                   */
/*                                                                     */
/* What travels is the ATAPI-visible play ledger: are we playing, are   */
/* we paused, did the last play run to completion, and the LBA range +  */
/* position.  Those are exactly the values READ SUB-CHANNEL reports.    */
/*                                                                     */
/* What does NOT travel is host staging — the backend pointer, the      */
/* 2352-byte frame, the sample cursor and the resampler accumulator.    */
/* The guest cannot observe any of it, and the backend pointer is a     */
/* host address that means nothing in another process.  Same call SB16  */
/* made for its PCM buffer and resampler.                              */
/*                                                                     */
/* ★The load STOPS FIRST, unconditionally.  That is the entire point:   */
/* the failure mode was a load leaving the previous guest's music       */
/* playing, and a payload that only knows how to START cannot fix that. */
/* ================================================================== */

typedef struct __attribute__((packed)) {
    UINT8  playing;
    UINT8  paused;
    UINT8  completed;
    UINT8  reserved;
    UINT32 start_lba;
    UINT32 end_lba;      /* exclusive */
    UINT32 cur_lba;
} cdda_snap_v1_t;

_Static_assert(sizeof(cdda_snap_v1_t) == 16, "CDDA payload must be 16 bytes");

static UINT32 cdda_snap_size_fn(void) { return (UINT32)sizeof(cdda_snap_v1_t); }

static void cdda_snap_save(void *buf)
{
    cdda_snap_v1_t *s = (cdda_snap_v1_t *)buf;
    for (UINTN i = 0; i < sizeof(*s); i++) ((UINT8 *)buf)[i] = 0;

    lock_t lk;
    lock_acquire(&lk);
    s->playing   = cdda.playing   ? 1 : 0;
    s->paused    = cdda.paused    ? 1 : 0;
    s->completed = cdda.completed ? 1 : 0;
    s->start_lba = cdda.start_lba;
    s->end_lba   = cdda.end_lba;
    s->cur_lba   = cdda.cur_lba;
    lock_release(&lk);
}

static EFI_STATUS cdda_snap_load(const void *buf, UINT32 size)
{
    if (size != sizeof(cdda_snap_v1_t)) return EFI_COMPROMISED_DATA;
    const cdda_snap_v1_t *s = (const cdda_snap_v1_t *)buf;

    /* Silence whatever the machine we are replacing had going.
     *
     * The one line below IS the fix; everything else in this function only
     * puts the incoming state back.  Log the transition — "was playing, the
     * snapshot says silent" is precisely the case that used to leave music
     * running forever, and it is invisible in the payload round-trip. */
    BOOLEAN was_playing = cdda_is_playing();
    cdda_stop();
    if (was_playing || s->playing)
        serial_printf("[cdda] snapshot load: playing %d -> %d (lba %u..%u)\n",
                      (UINT64)(was_playing ? 1 : 0), (UINT64)s->playing,
                      (UINT64)s->cur_lba, (UINT64)s->end_lba);

    if (s->playing) {
        /* Resume from the saved POSITION, not the original start — the range
         * already consumed must not play twice.  The backend is a property of
         * the attached media, not of the snapshot (D2: load onto the same disk
         * topology), so it comes from the live ATAPI drive. */
        cd_backend_t *cd = ata_first_cd_backend();
        if (cd && cdda_play(cd, s->cur_lba, s->end_lba)) {
            lock_t lk;
            lock_acquire(&lk);
            cdda.start_lba = s->start_lba;   /* cdda_play set this to cur_lba */
            cdda.paused    = s->paused ? TRUE : FALSE;
            lock_release(&lk);
        } else {
            serial_printf("[cdda] snapshot said playing %u..%u but no raw-capable "
                          "backend is attached — staying silent\n",
                          (UINT64)s->cur_lba, (UINT64)s->end_lba);
        }
    } else {
        /* Not playing.  `completed` still has to survive: READ SUB-CHANNEL
         * turns it into audio status 0x13, which is how MCI CDAudio learns a
         * track ended and starts the next one. */
        lock_t lk;
        lock_acquire(&lk);
        cdda.completed = s->completed ? TRUE : FALSE;
        lock_release(&lk);
    }
    return EFI_SUCCESS;
}

static snapshot_device_ops_t cdda_snap_ops = {
    .name        = "cdda",
    .magic       = 0x41444443U,    /* 'CDDA' */
    .version     = 1,
    .size        = cdda_snap_size_fn,
    .fingerprint = NULL,
    .save        = cdda_snap_save,
    .load        = cdda_snap_load,
};

void cdda_snap_register(void)
{
    snapshot_register(&cdda_snap_ops);
}
