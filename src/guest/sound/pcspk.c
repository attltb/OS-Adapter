/*
 * pcspk.c — PC speaker emulation with selectable backend.  See pcspk.h.
 */

#include "tools/evpoint.h"   /* speaker.on (DESIGN-MACRO §5.3) */
#include "guest/sound/pcspk.h"
#include "tools/gtime.h"   /* G — guest-visible time (DESIGN-PACER §9) */
#include "guest/pit/pit.h"
#include "tools/debug/config.h"   /* DEBUG_FREEZE — pcspk_watchdog_mutex gate */
#include "guest/sound/audio.h"
#include "guest/pit_spec.h"
#include "guest/i8042_spec.h"
#include "vm.h"
#include "lock.h"
#include "guest/debug/blkring.h"   /* §anomaly-dump — 비프 순간의 실행 경로 */
#include "tools/serial.h"
#include "tools/tsc.h"
#include <pthread.h>
#include <stdlib.h>   /* getenv · atoi — §box-baremetal */

/* Cluster B per-device locking (docs/device/DESIGN-DEVICE-LOCKING.md).  PC-speaker state
 * is cross-thread: BSP (guest port 0x61 / PIT-ch2 I/O) + the audio worker
 * (pcspk_render).  Route the delineated critical sections to a dedicated always-
 * on NON-recursive mutex (the global kvm_guest_lock was default-OFF).  Standalone
 * leaf — pcspk raises no IRQ and does no DMA, so it nests with no other device
 * lock.  Both the &lk and the legacy &pcspk_lock sites route here; the lock_t
 * args are vestigial. */
static pthread_mutex_t pcspk_mtx = PTHREAD_MUTEX_INITIALIZER;
static UINT64 pcspk_lk_acq;   /* §lock-cycles — 뮤텍스 안에서만 증가 */
#if DEBUG_FREEZE
pthread_mutex_t *pcspk_watchdog_mutex(void) { return &pcspk_mtx; }
/* §lock-cycles — 획득 «횟수».  워치독이 «지금 잡혀 있다»(trylock 실패)와
 * «계속 잡혔다 풀렸다»(정상 부하)를 가르는 유일한 신호다.  이 값이 틱 사이에
 * 늘었으면 그 락은 돌고 있는 것이지 물린 것이 아니다 (freeze.c §lock-deadlock). */
UINT64 pcspk_watchdog_acq(void) { return pcspk_lk_acq; }  /* freeze.c lock-deadlock probe */
#endif

#undef lock_acquire
#undef lock_release
#define lock_acquire(lkp) do { (void)(lkp); pthread_mutex_lock(&pcspk_mtx); pcspk_lk_acq++; } while (0)
#define lock_release(lkp) do { (void)(lkp); pthread_mutex_unlock(&pcspk_mtx); } while (0)

/* HOST_PIT backend (2026-11-18): the model below runs in full either way — port
 * 61h, CH2 counting and read-back are the guest's machine, not the host's.  Only
 * the OUTPUT differs: the mixer path synthesises the wave, the host path hands the
 * tone to this computer's speaker (host/pcspkr.c, Linux EV_SND).  The old host
 * path wrote the host 8254 directly — a stub on the Linux build, so it was silent. */
#include "host/pcspkr.h"
static void host_tone_update(void);

/* ================================================================== */
/* State                                                                */
/* ================================================================== */

static BOOLEAN          g_enabled;
static pcspk_backend_t  g_backend;

/* CH2 software shadow — only meaningful in AUDIO_MIXER backend.
 *   access:  82C54 RW field (1=LSB, 2=MSB, 3=LSB-then-MSB)
 *   mode:    82C54 counter mode 0..5 (mode 6/7 alias 2/3 per Intel datasheet)
 *   reload:  16-bit divisor (0 means 65536)
 *   wr_phase: 0=expect LSB, 1=expect MSB (only when access==3)
 *   wr_latch_lo: low byte staged during access==3 LSB write
 *   out_sticky: mode 0/1 latches OUT high after terminal count.  Cleared
 *               on reprogramming the mode word or a fresh reload.
 *   start_tsc: tsc_now() snapshot at the most recent count load (or gate
 *               rising edge) — used to lazily derive the OUT line for
 *               port 0x61 bit 5 reads. */
typedef struct {
    UINT8  access;
    UINT8  mode;
    UINT8  wr_phase;
    UINT8  wr_latch_lo;
    UINT8  out_sticky;
    UINT16 reload;
    UINT64 start_tsc;
    /* Counter latch/read (port 0x43 latch cmd → port 0x42 read).  Software
     * that times short intervals against CH2 (e.g. Prince of Persia's sound
     * tempo calibration) latches the counter then reads back how far it has
     * counted down.  Without this the read returned 0 and the calibration
     * produced garbage — see pit.c PORT_PIT_COUNTER2. */
    UINT16 latched_value;
    UINT8  latched;     /* a latch command is pending readout */
    UINT8  rd_phase;    /* LSB-then-MSB read phase (access==3) */
    UINT8  awaiting_count; /* control word written, initial count not loaded yet */
    /* §ch2-gate — the count register while GATE (port 0x61 bit 0) is low in a
     * mode where GATE suspends counting (0, 2, 3, 4).  The counter stops where it
     * is; it does NOT fall back to the initial count.  Software times intervals
     * exactly this way — gate on, work, gate off, read the frozen count (SpeedSys'
     * HDD test divided by the 0 we returned instead: «Divide overflow»). */
    UINT16 held;
} ch2_state_t;

static ch2_state_t ch2;

/* port 0x61 software shadow (AUDIO_MIXER backend).
 *   bit 0: timer 2 gate (counter runs when set)
 *   bit 1: speaker data (audio drive enable)
 *   bit 4: DRAM-refresh toggle — NOT ours: derived from PIT CH1's OUT
 *          pulses by pit_ch1_refresh_bit().  It used to be flipped once
 *          per read here, which made every BIOS delay loop exit on its
 *          second read (a ~0-second delay) and left CH1 unmodelled.
 * Other bits stay 0 — modern OSes don't read them via port 0x61.        */
static UINT8 port61_shadow;

/* Square-wave synthesis state (AUDIO_MIXER backend).
 *   phase_acc:  32-bit phase accumulator, MSB selects square-wave half.
 *   phase_inc:  per-output-sample increment.  Computed when reload
 *               changes via:
 *                 phase_inc = PIT_FREQ * 2^32 / (reload * AUDIO_RATE)
 *               so the square-wave frequency is PIT_FREQ / reload Hz.
 *               reload == 0 is treated as 65536 per 82C54 wraparound.   */
static UINT32 phase_acc;
static UINT32 phase_inc;

/* Single-bit DAC on real HW is loud; pick a comfortable mixed level.    */
#define PCSPK_AMPLITUDE  8000

/* Lock guards the 8254/0x61 shadow against the audio render callback,
 * which runs from a BSP timer separate from VMEXIT IO writes.           */
static lock_t pcspk_lock;

/* ================================================================== */
/* Helpers                                                              */
/* ================================================================== */

static void recompute_phase_inc(void)
{
    UINT32 reload = ch2.reload ? ch2.reload : 65536U;
    /* phase_inc = PIT_FREQ * 2^32 / (reload * AUDIO_RATE)               */
    UINT64 num = (UINT64)PIT_FREQ << 32;
    UINT64 den = (UINT64)reload * (UINT64)AUDIO_RATE;
    phase_inc = (UINT32)(num / den);
}

static void pcspk_render(void *ctx, INT16 *buf, UINT32 frames)
{
    (void)ctx;
    {   extern BOOLEAN kirq_kernel(void); extern void pit_kirq_ch2_pull(void);
        if (kirq_kernel() && (port61_shadow & 0x03) == 0x03) pit_kirq_ch2_pull();   /* §kirq — the divisor is in the kernel's counter 2 */
    }

    lock_t lk;
    lock_acquire(&lk);
    BOOLEAN audible = g_enabled
                   && g_backend == PCSPK_BACKEND_AUDIO_MIXER
                   && (port61_shadow & 0x03) == 0x03
                   && phase_inc != 0;
    UINT32 inc  = phase_inc;
    UINT32 acc  = phase_acc;
    lock_release(&lk);

    if (!audible) {
        for (UINT32 i = 0; i < frames * AUDIO_CHANNELS; i++)
            buf[i] = 0;
        return;
    }
    for (UINT32 f = 0; f < frames; f++) {
        acc += inc;
        INT16 s = (acc & 0x80000000U) ? PCSPK_AMPLITUDE : -PCSPK_AMPLITUDE;
        buf[f * AUDIO_CHANNELS + 0] = s;
        buf[f * AUDIO_CHANNELS + 1] = s;
    }

    /* Persist the advanced phase so the wave is continuous across ticks. */
    lock_acquire(&lk);
    phase_acc = acc;
    lock_release(&lk);
}

/* ================================================================== */
/* Reset                                                                */
/* ================================================================== */

static void pcspk_reset_state(void)
{
    /* Mirror Intel 82C54 power-on: counters halted (reload=0, mode=4
     * arbitrary).  Port 0x61 reset to all-zero (gate off, speaker off). */
    ch2.access      = 1;
    ch2.mode        = 0;
    ch2.wr_phase    = 0;
    ch2.wr_latch_lo = 0;
    ch2.out_sticky  = 0;
    ch2.reload      = 0;
    ch2.start_tsc   = 0;
    port61_shadow   = 0;
    phase_acc       = 0;
    phase_inc       = 0;
}

/* PIT ticks elapsed between an anchor and `now`, on the virtual clock.
 * ★The ONE forward formula.  ch2_out_bit(), ch2_live_count() and the
 * snapshot loader's re-anchoring all go through it — a second copy would
 * silently diverge from this one, which is precisely how ATA's lba_addr
 * broke (save read a stale ledger, load re-derived). */
static UINT64 ch2_ticks_between(UINT64 now, UINT64 anchor)
{
    return pit_ticks_in(now > anchor ? now - anchor : 0);   /* §pit-tsc — was µs-truncated: < 1 µs counted 0 CLKs */
}

/* Derive port 0x61 bit 5 (PIT CH2 OUT) lazily from ch2 state + TSC.
 * Matches QEMU `hw/audio/pcspk.c` / Bochs `iodev/pit.cc` semantics.
 * Called with pcspk_lock held; may update ch2.out_sticky for mode 0/1. */
/* Modes where GATE low suspends counting (82C54; 86Box ctr_tick).  In modes 1/5
 * GATE is a trigger only — the count keeps running. */
static BOOLEAN ch2_gate_suspends(void)
{
    UINT8 m = (UINT8)(ch2.mode & 7);
    return !(m == 1 || m == 5);
}

static UINT8 ch2_out_bit(void)
{
    UINT32 reload32 = ch2.reload ? ch2.reload : 65536U;

    /* ★The idle OUT level is HIGH for every mode except 0/1, and GATE=0 does
     * not mean "OUT reads 0".  Per the 82C54 datasheet a control-word write
     * forces OUT low only in mode 0 — modes 2/3 come up high — and pulling
     * GATE low in modes 2/3 sets OUT high IMMEDIATELY (mode 0/1 leave OUT
     * alone and merely suspend counting).  The reference agrees: 86Box's
     * counter holds its OUT while `ctr->gate == 0` (pit.c mode 2/3 arms both
     * `break` on a low gate) and port 0x61 bit 5 is the raw line
     * (`ppispeakon = new_out`, pit.c:862 → port_6x.c:93).
     *
     * We used to answer 0 here for an unprogrammed counter, citing QEMU's
     * dummy-refresh initial state, and we ignored the gate entirely.
     *
     * ★Two-axis measurement now backs it (2026-08-17, win95-predirscan-trio64,
     * Win95 Setup wizard — well past the POST window the earlier note could
     * only reach).  The snapshot both axes start from has CH2 mode=3 gate=0
     * out=1 with port61=0x0C, and the reads line up:
     *
     *     ours                     2C / 3C   61,048 / 60,864
     *     oracle (as it was)       0C / 1C   56,223 / 56,012
     *     oracle (after its fix)   2C / 3C   56,663 / 56,472
     *
     * The oracle's original 0 was NOT testimony against this rule — it was our
     * own 86Box snapshot loader leaving `ppispeakon` stale: it restores
     * `counters[2].out` by assignment, which never runs the OUT-change callback
     * that owns that global, and a gated CH2 never runs it again either.  Fixed
     * in tools/86box/src/src/osa_snap_pit.c; the row above is the A/B. */
    UINT8   mode  = (UINT8)(ch2.mode & 7);
    BOOLEAN idle_high = !(mode == 0 || mode == 1);
    if (!(port61_shadow & 0x01) && idle_high)
        return 1;                      /* GATE low: modes 2/3 force OUT high */
    if (!(port61_shadow & 0x01) && mode == 0)
        return ch2.out_sticky;         /* suspended: OUT stays where it was (§ch2-gate) */
    if (ch2.reload == 0 && !ch2.out_sticky)
        return idle_high ? 1 : 0;      /* control word written, no count yet */

    UINT64 ticks = ch2_ticks_between(guest_now(), ch2.start_tsc);

    switch (ch2.mode) {
    case 0:
    case 1:
        /* Interrupt on terminal count: OUT=0 until count expires, then
         * OUT=1 latched until the mode is reprogrammed. */
        if (ch2.out_sticky || ticks >= reload32)
            ch2.out_sticky = 1;
        return ch2.out_sticky;

    case 3:
        /* Square wave: OUT alternates every reload/2 PIT ticks.  Starts
         * high after the initial count load. */
        if (reload32 < 2) return 1;
        return ((ticks * 2U / reload32) & 1U) ? 0 : 1;

    case 2:
    case 4:
    case 5:
    default:
        /* Rate generator / strobe modes: OUT is high most of the time,
         * dropping for one tick at TC.  Tight-window pulse is invisible
         * via lazy polling — report high. */
        return 1;
    }
}

/* Current CH2 16-bit downcounter value (lazy, TSC-derived) — what a
 * latch+read of the counter returns.  Counts only while the gate (port
 * 0x61 bit 0) is high; same clock model as ch2_out_bit().  Caller holds
 * pcspk_lock. */
static UINT16 ch2_live_count(void)
{
    UINT32 reload32 = ch2.reload ? ch2.reload : 65536U;
    if (ch2.awaiting_count)
        return (UINT16)reload32;          /* control word written, no count loaded */
    if (!(port61_shadow & 0x01) && ch2_gate_suspends())
        return ch2.held;                  /* §ch2-gate — frozen where GATE fell */
    UINT64 ticks = ch2_ticks_between(guest_now(), ch2.start_tsc);
    switch (ch2.mode) {
    case 0:
    case 1:
        /* interrupt-on-TC / hw-retriggerable: reload→0, wraps, keeps going */
        return (UINT16)(reload32 - ticks);
    case 3:
        /* §mode3-read — square wave: decrements by two, reloads every half (pit.c) */
        return pit_mode3_count(reload32, (UINT32)(ticks % reload32));
    case 2:
    default:
        /* rate generator: cycles reload→1→reload */
        return (UINT16)(reload32 - (UINT32)(ticks % reload32));
    }
}

/* ================================================================== */
/* Public API                                                           */
/* ================================================================== */

void pcspk_init(BOOLEAN enabled, pcspk_backend_t backend)
{
    /* §box-baremetal — the box runner (a window on a desktop OS · OSA_REMOTE) has no speaker of this computer to
     * drive: Host PIT is a bare-metal option there, and the speaker goes through the mixer like (auto) would
     * (2026-11-26 user: options the box runner cannot give are void in it — the machine keeps its setting for bare
     * metal). */
    {   const char *r = getenv("OSA_REMOTE");
        if (enabled && backend != PCSPK_BACKEND_AUDIO_MIXER && r && atoi(r) > 0) {
            serial_print("[PCSPK] Host PIT is bare metal only - the box runner plays the speaker through the mixer\n");
            backend = PCSPK_BACKEND_AUDIO_MIXER;
        }
    }
    g_enabled = enabled;
    g_backend = backend;
    pcspk_reset_state();

    if (!enabled) {
        serial_print("[PCSPK] disabled\n");
        return;
    }

    if (backend == PCSPK_BACKEND_AUDIO_MIXER) {
        /* sb16lvl «spk»: 86Box −22.1 dBFS at 81 (user: the old 128 was too loud).  Now Staging's
         * −23.25, by §vol-staging in sb16.c. */
        audio_register_source(pcspk_render, NULL, 72);   /* §vol-staging: 81 was +1.0 dB over Staging */
        serial_print("[PCSPK] backend=audio_mixer\n");
    } else {
        serial_print(host_pcspkr_present() ? "[PCSPK] backend=host_pit (this computer's speaker)\n"
                                           : "[PCSPK] backend=host_pit - but this computer has no speaker device: silent\n");
    }
}

void pcspk_pit_ch2_ctrl(UINT8 val)
{
    if (!g_enabled) return;

    UINT8 acc  = (val >> 4) & 0x03;
    UINT8 mode = (val >> 1) & 0x07;
    if (mode > 5) mode &= 0x03;   /* mode 6/7 alias 2/3 per Intel datasheet */

    /* Latch command (acc==0): snapshot the live counter for read-back via
     * port 0x42 (pcspk_pit_ch2_count_read).  Used by interval-timing code
     * such as PoP's sound tempo calibration. */
    if (acc == 0) {
        lock_acquire(&pcspk_lock);
        ch2.latched_value = ch2_live_count();
        ch2.latched       = 1;
        ch2.rd_phase      = 0;
        lock_release(&pcspk_lock);
        return;
    }

    lock_acquire(&pcspk_lock);
    ch2.access      = acc;
    ch2.mode        = mode;
    ch2.wr_phase    = 0;
    ch2.wr_latch_lo = 0;
    /* ★reload 를 지우지 않는다.  8254 의 제어어 쓰기는 카운터를 **멈출 뿐**
     * 카운트 레지스터를 지우지 않는다 — 새 초기값이 실릴 때까지 0x42 읽기는
     * 직전 값을 그대로 돌려준다(CH0 이 halt_count 로 이미 그렇게 한다).
     *
     * ★실측 2026-08-11, Second Reality: 게스트가 CH2 에 0xFFFF 를 싣고 잠시 뒤
     * 제어어를 다시 써서 되읽어 «얼마나 흘렀나» 를 잰다.  여기서 reload 를 0 으로
     * 지우면 ch2_live_count() 가 그 0 을 «65536» 으로 읽어 (UINT16)65536 = **0** 을
     * 돌려준다 — 정본은 0xFFFF 를 준다(포트 로그 대조: 우리 354/354 회 0x0000,
     * 86Box 1220/1220 회 0xFFFF).  그 0 으로 계산한 대기가 끝나지 않아 데모가
     * 다음 파트를 못 띄우고 화면이 흰 팔레트인 채로 굳었다. */
    ch2.awaiting_count = 1;
    ch2.out_sticky  = 0;
    phase_inc       = 0;     /* halted until initial count loaded */
    lock_release(&pcspk_lock);
    host_tone_update();
}

void pcspk_pit_ch2_data(UINT8 val)
{
    if (!g_enabled) return;

    BOOLEAN reload_complete = FALSE;
    lock_acquire(&pcspk_lock);
    switch (ch2.access) {
    case 1:                                  /* LSB only */
        ch2.reload = val;
        reload_complete = TRUE;
        break;
    case 2:                                  /* MSB only */
        ch2.reload = (UINT16)val << 8;
        reload_complete = TRUE;
        break;
    case 3:                                  /* LSB then MSB */
        if (ch2.wr_phase == 0) {
            ch2.wr_latch_lo = val;
            ch2.wr_phase    = 1;
        } else {
            ch2.reload   = ((UINT16)val << 8) | ch2.wr_latch_lo;
            ch2.wr_phase = 0;
            reload_complete = TRUE;
        }
        break;
    default:
        break;
    }
    if (reload_complete) {
        ch2.start_tsc      = guest_now();
        ch2.held           = ch2.reload;  /* a gated counter holds its fresh count */
        ch2.out_sticky     = 0;
        ch2.awaiting_count = 0;   /* 초기값이 실렸다 — 이제 다시 센다 */
        recompute_phase_inc();
    }
    lock_release(&pcspk_lock);
    if (reload_complete) host_tone_update();
}

UINT8 pcspk_pit_ch2_count_read(void)
{
    if (!g_enabled) return 0xFF;

    lock_acquire(&pcspk_lock);
    /* For LSB-then-MSB reads of a running counter, implicitly latch on the
     * first byte so the two halves are coherent (real software latches
     * explicitly, but be robust). */
    if (ch2.access == 3 && ch2.rd_phase == 0 && !ch2.latched) {
        ch2.latched_value = ch2_live_count();
        ch2.latched       = 1;
    }
    UINT16 cnt = ch2.latched ? ch2.latched_value : ch2_live_count();
    UINT8 ret;
    if (ch2.access == 2) {                 /* MSB only */
        ret = (UINT8)(cnt >> 8);
        ch2.latched = 0;
    } else if (ch2.access == 3) {          /* LSB then MSB */
        if (ch2.rd_phase == 0) {
            ret = (UINT8)cnt;
            ch2.rd_phase = 1;
        } else {
            ret = (UINT8)(cnt >> 8);
            ch2.rd_phase = 0;
            ch2.latched  = 0;
        }
    } else {                              /* LSB only (access 1, or undefined) */
        ret = (UINT8)cnt;
        ch2.latched = 0;
    }
    lock_release(&pcspk_lock);
    return ret;
}

static UINT64 ch2_anchor_for_ticks(UINT64 now, UINT64 ticks_target);   /* §ch2-gate resume */

void pcspk_port61_write(UINT8 val)
{
    /* ★§anomaly-dump 의 BEEP 트리거는 제거했다 (2026-08-23, 사용자 지시).
     *
     * 옛 주석은 「스피커 데이터 비트가 서는 순간이 곧 비프이고, 증상 그 자체가
     * 조건이라 **오탐이 없다**」고 적고 있었다.  그 전제가 틀렸다: 잡으려던 것은
     * S3 VBIOS 의 «에러» 비프인데, 포트 0x61 의 데이터 비트는 **정상 실행에서도**
     * 선다 — POST 완료 비프, 키보드 버퍼 삑, DOS/BIOS 의 BEL, 앱 효과음.
     * 실측 2026-08-23: 발화의 29/30 이 오탐이었고, 그중 하나는 그냥 Award BIOS 가
     * 낸 비프였다(`[beep-src] port61 <- 3f at f000:edf9`).
     *
     * 비용이 오탐률에 비해 컸다: 발화 한 번마다 **vCPU 스레드 위에서** 20 MB 링을
     * META 에 쓰고(/BLKBEEP.BIN) 전체 스냅샷까지 요청한다.  META 를 채우고 수백 ms
     * 를 먹으며, 그 경로가 막히면 vCPU 만 멎어 「프리징」과 구별이 안 된다 —
     * blkring.c §anom-off 가 그 위험을 이미 적어 두고 있었다.
     *
     * 채집 틀 자체(blkring_anomaly)는 남는다: TRIPLE / PF0 / WWAT 는 증상이
     * 곧 결함이라 이 문제가 없다.  S3 뱅크 시험의 에러 비프를 다시 잡아야 하면
     * 「비프」가 아니라 **그 시험 국면**을 조건으로 걸어라. */

    if (!g_enabled) return;
    lock_acquire(&pcspk_lock);
    /* ★Bits 3:0 are all guest-writable and all read back — not just the two
     * speaker bits.  The old mask (`val & 0x03`) dropped bit 2 (parity-check
     * enable) and bit 3 (I/O-channel-check enable) on the floor, and the
     * comment that justified it ("parity status … not writable from the
     * speaker-control perspective") confused the STATUS bits 7:6 with the
     * ENABLE bits 3:2 that sit next to the speaker controls in the same
     * register.  Port 0x61 is System Control Port B — a chipset register that
     * merely happens to carry two speaker bits; the guest owns the low nibble.
     *
     * Reference: port_6x.c port_6x_write — `ppi.pb = (ppi.pb & 0x10) | (val &
     * 0x0f)`, i.e. keep only the internal refresh bit and take the whole low
     * nibble from the guest; port_61_read_simple then returns `pb & 0x1f`
     * plus bit 5 from the speaker output.
     *
     * Measured 2026-08-12 across a real-Award POST, same ini on both axes:
     *
     *     ours    61 → 10 / 00                (bits 3:2 always clear)
     *     oracle  61 → 0C / 1C / 2C / 3C      (bits 3:2 always SET — the BIOS
     *                                          enables both checks early and
     *                                          reads them back all POST long)
     */
    /* §ch2-gate — GATE edges, as 86Box pit_ctr_set_gate / ctr_tick:
     *   falling, modes 0/2/3/4: counting stops — capture the count (and OUT, for
     *            mode 0's sticky high) BEFORE the gate reads low;
     *   rising,  modes 1/2/3/5: restart from the initial count (mode 1/5 trigger,
     *            mode 2/3 reload);  modes 0/4: resume from the frozen count. */
    UINT8 prev_gate = port61_shadow & 0x01;
    UINT8 new_gate  = val & 0x01;
    if (prev_gate && !new_gate && ch2_gate_suspends() && !ch2.awaiting_count) {
        ch2.held = ch2_live_count();
        (void)ch2_out_bit();
    }
    port61_shadow = (port61_shadow & ~0x0F) | (val & 0x0F);
    if (!prev_gate && new_gate) {
        UINT8 m = (UINT8)(ch2.mode & 7);
        UINT64 now = guest_now();
        if (m == 0 || m == 4) {
            UINT32 reload32 = ch2.reload ? ch2.reload : 65536U;
            ch2.start_tsc = ch2_anchor_for_ticks(now, (UINT64)((reload32 - ch2.held) & 0xFFFFu));
        } else {
            ch2.start_tsc  = now;
            ch2.out_sticky = 0;
        }
    }
    lock_release(&pcspk_lock);
    host_tone_update();
}

/* The host path's output: the tone a square-wave CH2 makes while both speaker
 * bits are up, else silence.  Other counter modes are not a steady tone and a
 * tone generator cannot follow them — those stay silent on this path. */
static void host_tone_update(void)
{
    {   /* §mac-events speaker.on — a steady tone starts (both speaker bits up, a square wave counting): told once the
         * guest has both the bits and the count in place, in whichever order it sets them */
        static BOOLEAN was;
        lock_acquire(&pcspk_lock);
        const UINT32 rl = ch2.reload ? ch2.reload : 65536U;
        const BOOLEAN now = (port61_shadow & 0x03) == 0x03 && !ch2.awaiting_count &&
                            ((ch2.mode & 3) == 3 || (ch2.mode & 3) == 2);
        lock_release(&pcspk_lock);
        if (now && !was && evp_on(EVP_SPEAKER_ON)) evp_fire(EVP_SPEAKER_ON, (INT64)(PIT_FREQ / rl), 0, 0, NULL);
        was = now;
    }
    if (!g_enabled || g_backend != PCSPK_BACKEND_HOST_PIT) return;
    lock_acquire(&pcspk_lock);
    UINT32 reload = ch2.reload ? ch2.reload : 65536U;
    BOOLEAN on = (port61_shadow & 0x03) == 0x03 && !ch2.awaiting_count &&
                 ((ch2.mode & 3) == 3 || (ch2.mode & 3) == 2);
    lock_release(&pcspk_lock);
    host_pcspkr_tone(on ? (unsigned)(PIT_FREQ / reload) : 0u);
}

UINT8 pcspk_port61_read(void)
{
    if (!g_enabled) return 0;
    lock_acquire(&pcspk_lock);
    UINT8 out_bit = ch2_out_bit();
    UINT8 r = port61_shadow | pit_ch1_refresh_bit() | (UINT8)(out_bit << 5);
    lock_release(&pcspk_lock);
    return r;
}

/* ================================================================== */
/* §pcspk-snap — snapshot bridge for pit.c's 8254 payload (pcspk.h)     */
/* ================================================================== */

/* Anchor whose elapsed-tick count is exactly `ticks_target` under
 * ch2_ticks_between().  The forward map is one floor at TSC precision
 * (§pit-tsc) and a PIT CLK spans thousands of TSC ticks, so every tick count
 * is reachable: the smallest span reaching `ticks_target` is the ceiling below,
 * and the loop only guards rounding.  (The old µs-truncated map skipped about
 * one count in six and needed a search + the saver-side fold below.)
 *
 * Exactness matters beyond taste: save->load->save must be byte-identical or
 * the round-trip gate reports pit as dirty on every run and stops being a
 * signal. */
static UINT64 ch2_anchor_for_ticks(UINT64 now, UINT64 ticks_target)
{
    if (tsc_per_us == 0)
        return now;
    UINT64 den  = (UINT64)tsc_per_us * 1000000ULL;
    UINT64 back = (UINT64)((((unsigned __int128)ticks_target * den) + PIT_FREQ - 1) / PIT_FREQ);
    for (UINTN i = 0; i < 4 && back <= now; i++) {
        UINT64 got = ch2_ticks_between(now, now - back);
        if (got == ticks_target) break;
        if (got < ticks_target) back++; else if (back) back--;
    }
    return back <= now ? now - back : 0;
}

/* CLKs into the current period that a counter value read `count` means — the
 * inverse of ch2_live_count() for the loader.  Mode 3 reads every value twice
 * per period (once in each half), so the OUT level that travelled with it says
 * which half (OUT high = first half, as ch2_out_bit()). */
static UINT64 ch2_ticks_for_count(UINT32 reload32, UINT32 count, UINT8 out)
{
    if ((ch2.mode & 3) != 3 || reload32 < 2)                    /* modes 0/1/2/4/5: count = reload − ticks */
        return count <= reload32 ? (UINT64)(reload32 - count) : 0;
    UINT32 high = (reload32 + 1) / 2;
    if (count >= reload32) return out ? 0 : high;               /* the reload point of either half */
    if (reload32 & 1) {
        if (out) return (reload32 + 1 - count) / 2;             /* -1 then -2s */
        return high + (reload32 - 1 - count) / 2;               /* -3 then -2s */
    }
    return (reload32 - count) / 2 + (out ? 0 : reload32 / 2);
}

void pcspk_snap_save(pcspk_snap_t *out)
{
    for (UINTN i = 0; i < sizeof(*out); i++) ((UINT8 *)out)[i] = 0;

    /* Both paths keep the whole model in software (2026-11-18), so both save it. */
    if (!g_enabled)
        return;

    lock_acquire(&pcspk_lock);
    out->access        = ch2.access;
    out->mode          = ch2.mode;
    out->wr_phase      = ch2.wr_phase;
    out->rd_phase      = ch2.rd_phase;
    out->wr_latch_lo   = ch2.wr_latch_lo;
    out->latched       = ch2.latched;
    out->latched_value = ch2.latched_value;
    out->awaiting_count = ch2.awaiting_count;
    out->reload        = ch2.reload;
    /* ★low nibble, not just the two speaker bits — bits 3:2 are the
     * guest's parity / channel-check enables and a load must not
     * silently clear them (they read back all POST long). */
    out->port61        = port61_shadow & 0x0F;
    /* count / out are DERIVED (TSC vs start_tsc).  They are what the
     * architecture exposes, so they are what travels — save and load
     * must compute them the same way or the pair silently drifts, which
     * is exactly how ATA's lba_addr went wrong.  Both sides go through
     * ch2_live_count() / ch2_out_bit(), and the loader inverts them
     * (ch2_ticks_for_count + ch2_anchor_for_ticks). */
    out->count         = ch2_live_count();
    out->out           = ch2_out_bit();
    lock_release(&pcspk_lock);
}

static void pcspk_ch2_set(const pcspk_snap_t *in);
void pcspk_snap_load(const pcspk_snap_t *in)
{
    if (!g_enabled)
        return;

    /* ★0x61 은 대입이 아니라 «게스트가 하던 그 쓰기» 로 되돌린다 — 게이트
     * 상승 에지 처리까지 원래 코드가 하게 둔다.  뒤에서 start_tsc 를 count
     * 로 다시 앵커하므로 여기서 리셋되는 것은 무해하다. */
    pcspk_port61_write(in->port61 & 0x0F);
    pcspk_ch2_set(in);
}
/* §kirq — counter 2 lives in the KVM kernel on the HV engine: its state comes back here (61h · the tone) without
 *   replaying a 61h write.  The audio phase carries on when only the count moved. */
void pcspk_ch2_sync(const pcspk_snap_t *in)
{
    if (!g_enabled) return;
    UINT32 keep = phase_acc;
    UINT16 r0 = ch2.reload;
    pcspk_ch2_set(in);
    if (in->reload == r0) phase_acc = keep;
    else host_tone_update();
}
static void pcspk_ch2_set(const pcspk_snap_t *in)
{
    lock_acquire(&pcspk_lock);
    ch2.access        = in->access;
    ch2.mode          = in->mode;
    ch2.wr_phase      = in->wr_phase;
    ch2.rd_phase      = in->rd_phase;
    ch2.wr_latch_lo   = in->wr_latch_lo;
    ch2.latched       = in->latched;
    ch2.latched_value = in->latched_value;
    ch2.awaiting_count = in->awaiting_count;
    ch2.reload        = in->reload;

    /* Re-anchor start_tsc so the next ch2_live_count() reproduces exactly
     * the count that travelled — and with GATE low that count is the frozen one. */
    {
        UINT32 reload32 = ch2.reload ? ch2.reload : 65536U;
        UINT64 consumed = ch2_ticks_for_count(reload32, in->count, in->out);
        ch2.start_tsc   = ch2_anchor_for_ticks(guest_now(), consumed);
        ch2.held        = in->count;
    }
    /* out_sticky is the mode 0/1 latch.  It is not free-standing state we
     * can invent — re-derive it from the OUT level that travelled. */
    ch2.out_sticky = (in->mode <= 1) ? (in->out ? 1 : 0) : 0;

    /* phase_inc is a pure function of reload — re-derive, never carry a
     * second ledger.  phase_acc is free-running audio phase; drop it. */
    recompute_phase_inc();
    phase_acc = 0;
    lock_release(&pcspk_lock);
}
