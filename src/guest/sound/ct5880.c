/*
 * Creative CT5880 — Ensoniq AudioPCI 97 register model (DESIGN-P4-CLASS §7B · S2).
 *
 * Sources: Ensoniq ES1373 preliminary spec r1.8 (1998-05, the CT5880 is a member of this family — no CT5880
 * data sheet exists; docs/ref/datasheets/Ensoniq-ES1373-*) for the register map §7 and the configuration
 * space; ES1371 spec r1.1 for the same blocks; Linux sound/pci/ens1370.c (an independent axis — a driver, not
 * an emulator) for the sample-rate-converter RAM layout the data sheets leave out (ES_SMPREG_* · the
 * dac/adc_rate formulas) and the CT5880 revision IDs.  86Box snd_audiopci.c is NOT the source of this file.
 *
 * ── 무엇이 있나 (S2 1 차) ─────────────────────────────────────────────────
 *  · PCI 함수 (1274:5880 · 0401 · I/O BAR 64 B · INTA · PM 능력 DCh · 40h SUBSYSID_WEN 으로 하위 ID 쓰기)
 *  · 레지스터 전부 (§7.1-7.9): 제어/상태 · UART (송신 늘 준비 · 받는 것 없음) · 메모리 페이지 + 16 쪽 ·
 *    SRC RAM 128 칸 · 코덱 포트 (→ ac97_codec) · legacy (저장만 — 트랩·NMI 는 S2e) · S/PDIF 상태 · 시리얼
 *    제어 · 샘플 카운터 셋 · 채널 프레임 레지스터
 *  · DAC1 · DAC2 재생: G 시계로 48 kHz 출력 프레임마다 SRC 비율로 원본 샘플을 DMA 로 읽고 (8/16 비트 ·
 *    모노/스테레오 · 루프/스톱 · 일시정지) 샘플 카운터가 0 을 지날 때 인터럽트 — GUS 와 같은 «G 시계 생산 →
 *    링 → 렌더 소비» (gus.c).  SRC 볼륨 (7Ch-7Fh · 4096 = 1 배) · 코덱 PCM (18h) × 마스터 (02h) 이득.
 *  · ADC (S2 2 차): 코덱 녹음 선택 (1Ah) 대로 — Mic · Line = 호스트 잭 (§audio-in · SB16 과 같은 규칙: 녹음하는
 *    동안만 연다) · CD = 드라이브의 CD 탭 (§rec-tap) · Stereo Mix / Mono Mix = 우리 출력 믹스 (마스터 앞) ·
 *    그 밖 (Video · Aux · Phone) 은 무음.  48 kHz 코덱 프레임을 ADC 비율로 상자 평균 · 녹음 이득 1Ch · 마이크 +20 dB (0Eh b6).
 *    ★아날로그 입력의 «재생 믹스» (Mic·Line 볼륨 0Eh·10h) 는 내지 않는다 — 호스트 마이크를 늘 열어 둬야 해서.
 *    CD 는 cdda.c 가 직접 내고 이득만 여기 (코덱 CD 12h × 마스터 02h).
 *    케이블 (CD · Mic · Line) 은 Blaster 가 없을 때만 이 칩 것 (machine.c ct5880_connect).
 *  · UART (S2 2 차): 송신만 — CONTROL b3 UART_EN 일 때 08h 쓰기 = MIDI Out 슬롯의 모듈로 (mpu401_sb_midi_out) ·
 *    늘 송신 준비 · 09h 제어 b6:5 = 01 이면 송신 인터럽트 (상태 b10 · STATUS b3).  받기는 없음 (MIDI In 없음).
 *  · 4 스피커 (STATUS rear 비트 27·26·24 · 코덱 서라운드 38h): 호스트 출력이 스테레오라 앞 두 채널로 접는다 (지금 꼴 그대로).
 *  · Legacy (18h): 저장만.  SB/FM/MPU 포트 가로채기 → SERR# (NMI) 는 없다 — VMM 에 NMI 주입 길이 없고 DOS TSR
 *    (Creative SBPCI) 없이는 시험할 수 없다.  DOS 소리는 SB 카드 슬롯이 맡는다.
 */

#include "guest/sound/ct5880.h"
#include <stdlib.h>                  /* getenv — CT5880_LEVEL */
#include "guest/sound/ac97_codec.h"
#include "guest/sound/audio.h"
#include "guest/pci/pci_emu.h"
#include "guest/pci/pci_irq.h"
#include "guest/machine.h"
#include "guest/command.h"          /* mem_read8 / mem_write8 — bus-master DMA */
#include "guest/sound/sb16.h"        /* sb16_rec_tap_take — the CD input tap */
#include "guest/sound/mpu401.h"      /* mpu401_sb_midi_out — the MIDI wire */
#include "host/audio.h"              /* §audio-in — the host jacks */
#include "tools/serial.h"
#include "tools/timer.h"
#include "tools/gtime.h"
#include "tools/tsc.h"
#include "tools/snapshot.h"

#define CT_REV          0x02        /* «CT5880REV_CT5880_C» (Linux) — which stepping the GA-8IRX carries is unknown */
#define CT_IO_BYTES     64

/* registers (I/O offsets) */
#define R_CONTROL   0x00
#define R_STATUS    0x04
#define R_UART      0x08
#define R_MEMPAGE   0x0C
#define R_SRC       0x10
#define R_CODEC     0x14
#define R_LEGACY    0x18
#define R_CHSTAT    0x1C
#define R_SERIAL    0x20
#define R_DAC1CNT   0x24
#define R_DAC2CNT   0x28
#define R_ADCCNT    0x2C
#define R_MEMDATA   0x30

/* CONTROL */
#define C_BYPASS_P1 (1u << 31)
#define C_BYPASS_P2 (1u << 30)
#define C_BYPASS_R  (1u << 29)
#define C_UART_EN   (1u << 3)
#define C_DAC1_EN   (1u << 6)
#define C_DAC2_EN   (1u << 5)
#define C_ADC_EN    (1u << 4)
/* STATUS */
#define S_INTR      (1u << 31)
#define S_UART      (1u << 3)
#define S_DAC1      (1u << 2)
#define S_DAC2      (1u << 1)
#define S_ADC       (1u << 0)
#define S_ONES      0x7F080E00u
/* SERIAL */
#define SE_P1_INTEN (1u << 8)
#define SE_P2_INTEN (1u << 9)
#define SE_R1_INTEN (1u << 10)
#define SE_P1_PAUSE (1u << 11)
#define SE_P2_PAUSE (1u << 12)

/* SRC RAM (Linux ES_SMPREG_*) */
#define SMP_DAC1    0x70
#define SMP_DAC2    0x74
#define SMP_ADC     0x78
#define SMP_VOL_ADC 0x6C
#define SMP_VOL_D1  0x7C
#define SMP_VOL_D2  0x7E
#define SMP_TRUNC_N 0
#define SMP_INT     1
#define SMP_FRAC    3

enum { CH_DAC1, CH_DAC2, CH_ADC, CH_N };

typedef struct {
    UINT32 control, status, legacy, chstat, serial, mempage;
    UINT32 src_reg, codec_reg;          /* the last read data latched in each */
    UINT16 cnt[CH_N];                   /* sample count (samples − 1) — low word of 24h/28h/2Ch */
    UINT16 cur[CH_N];                   /* current sample counter — high word */
    UINT32 mem[16][4];                  /* 16 pages × 16 bytes at 30h-3Fh (page 0Ch/0Dh = frame registers) */
    UINT16 src[128];
    UINT8  uart_ctrl;
    /* channel engine */
    UINT32 pos[CH_N];                   /* byte offset in the buffer */
    UINT64 acc[CH_N];                   /* rate accumulator, 32.32 source samples */
    INT16  prev[CH_N][2], curs[CH_N][2];
    UINT8  running[CH_N];               /* enabled and not stopped */
    INT64  in_sum[2];                   /* ADC: codec frames since the last stored sample (box average) */
    UINT32 in_n;
    INT32  in_last[2];
    UINT8  irq_level;
    UINT8  subsys_wen;
    ac97_codec_t codec;
} ct_t;

static ct_t           g;
static pci_device_t  *g_pci;
static int            g_timer = -1;
static BOOLEAN        g_cables;                  /* CD · Mic · Line are ours (no Blaster took them) */
static BOOLEAN        g_jack_on[HOST_IN_JACKS];  /* a host device behind the jack */

/* The inputs the ADC reads: the two host jacks and the CD tap (host-side state, not in the snapshot). */
enum { IN_MIC = HOST_IN_MIC, IN_LINE = HOST_IN_LINE, IN_CD, IN_N };
static struct { INT16 hb[64 * 2]; UINT32 hn, hi; } g_in[IN_N];

/* ---- G-clock output ring (gus.c's shape) ---- */
#define RING_FRAMES 16384u
#define RING_MASK   (RING_FRAMES - 1u)
#define CT_LAG_US   20000u
#define CT_SLIP_US  60000u
static INT16           g_ring[RING_FRAMES][2];
static volatile UINT64 g_ring_head;
static UINT64          g_ring_t0, g_out_t, g_out_frac, g_rd;
static INT16           g_hold[2];

/* ================================================================== */
/* Interrupts                                                          */
/* ================================================================== */
static BOOLEAN uart_txint(void) { return (g.control & C_UART_EN) && ((g.uart_ctrl >> 5) & 3) == 1; }   /* txrdy is always 1 */

static void irq_refresh(void)
{
    if (uart_txint()) g.status |= S_UART; else g.status &= ~S_UART;
    UINT32 pend = g.status & (S_UART | S_DAC1 | S_DAC2 | S_ADC);
    if (pend) g.status |= S_INTR; else g.status &= ~S_INTR;
    UINT8 lv = pend != 0;
    if (lv == g.irq_level) return;
    g.irq_level = lv;
    pci_irq_set_level(g_pci, PCI_INTA, lv);
}

/* ================================================================== */
/* Channels                                                            */
/* ================================================================== */
static UINT32 *frame_regs(int ch) { return ch == CH_ADC ? g.mem[0x0D] : &g.mem[0x0C][ch == CH_DAC1 ? 0 : 2]; }
static UINT32  buf_bytes(int ch)  { return ((frame_regs(ch)[1] & 0xFFFF) + 1u) * 4u; }
static UINT32  fmt(int ch)        { return (g.serial >> (ch == CH_DAC1 ? 0 : ch == CH_DAC2 ? 2 : 4)) & 3u; }   /* b1 16-bit · b0 stereo */

/* Source samples per second the SRC asks of channel `ch` (Linux snd_es1371_dac*_rate / adc_rate inverted). */
static UINT32 ch_rate(int ch)
{
    if ((ch == CH_DAC1 && (g.control & C_BYPASS_P1)) || (ch == CH_DAC2 && (g.control & C_BYPASS_P2))
        || (ch == CH_ADC && (g.control & C_BYPASS_R)))
        return 48000;                                    /* SRC bypassed: the codec's own rate */
    UINT8 base = ch == CH_DAC1 ? SMP_DAC1 : ch == CH_DAC2 ? SMP_DAC2 : SMP_ADC;
    UINT64 freq = ((UINT64)(g.src[base + SMP_INT] >> 10) << 15) | (g.src[base + SMP_FRAC] & 0x7FFF);
    if (!freq) return 0;
    if (ch != CH_ADC) return (UINT32)((freq * 3000u + 16384u) >> 15);
    UINT32 n = (g.src[base + SMP_TRUNC_N] >> 4) & 0x1F;
    return n ? (UINT32)(((UINT64)48000u << 15) * n / freq) : 0;
}

static UINT32 frame_bytes(int ch) { UINT32 f = fmt(ch); return (f & 2 ? 2u : 1u) * (f & 1 ? 2u : 1u); }

/* One sample frame passed: the counter, the interrupt, loop / stop (§7.8 serial control). */
static void count_sample(int ch)
{
    if (g.cur[ch] == 0) {
        static const UINT32 ien[CH_N] = { SE_P1_INTEN, SE_P2_INTEN, SE_R1_INTEN };
        static const UINT32 sbit[CH_N] = { S_DAC1, S_DAC2, S_ADC };
        static const UINT32 loop_stop[CH_N] = { 1u << 13, 1u << 14, 1u << 15 };
        if (g.serial & ien[ch]) { g.status |= sbit[ch]; g.status = (g.status & ~(3u << 6)) | ((UINT32)ch << 6); irq_refresh(); }
        g.cur[ch] = g.cnt[ch];
        if (g.serial & loop_stop[ch]) g.running[ch] = 0;   /* stop mode: the channel holds its last sample */
    } else {
        g.cur[ch]--;
    }
}

static void advance_pos(int ch, UINT32 n)
{
    UINT32 sz = buf_bytes(ch);
    g.pos[ch] += n;
    if (g.pos[ch] >= sz) g.pos[ch] = 0;
    UINT32 *fr = frame_regs(ch);
    fr[1] = (fr[1] & 0xFFFF) | ((g.pos[ch] >> 2) << 16);
}

/* Fetch the next source frame of a DAC channel into curs[]. */
static void dac_fetch(int ch)
{
    UINT32 f = fmt(ch), addr = frame_regs(ch)[0] + g.pos[ch];
    INT16 l, r;
    if (f & 2) {
        l = (INT16)(mem_read8(addr) | (mem_read8(addr + 1) << 8));
        r = (f & 1) ? (INT16)(mem_read8(addr + 2) | (mem_read8(addr + 3) << 8)) : l;
    } else {
        l = (INT16)(((INT32)mem_read8(addr) - 128) << 8);    /* 8-bit: the MSB inverted (unsigned) */
        r = (f & 1) ? (INT16)(((INT32)mem_read8(addr + 1) - 128) << 8) : l;
    }
    g.prev[ch][0] = g.curs[ch][0]; g.prev[ch][1] = g.curs[ch][1];
    g.curs[ch][0] = l; g.curs[ch][1] = r;
    advance_pos(ch, frame_bytes(ch));
    count_sample(ch);
}

static INT16 clip16(INT32 v) { return (INT16)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }
static INT32  g_adc_peak;     /* CT5880_LEVEL: the recorded samples' peak this second */
static UINT32 g_uart_bytes;   /* CT5880_LEVEL: MIDI bytes sent this second */
static INT32  g_in_peak;      /* CT5880_LEVEL: the selected inputs before the record gain */

/* One sample to the record buffer: the codec frames since the last one, averaged. */
static void adc_store(void)
{
    if (g.in_n) {
        g.in_last[0] = (INT32)(g.in_sum[0] / g.in_n);
        g.in_last[1] = (INT32)(g.in_sum[1] / g.in_n);
        g.in_sum[0] = g.in_sum[1] = 0;
        g.in_n = 0;
    }
    UINT32 f = fmt(CH_ADC), addr = frame_regs(CH_ADC)[0] + g.pos[CH_ADC];
    INT16 l = clip16(g.in_last[0]), r = clip16(g.in_last[1]);
    { INT32 a = l < 0 ? -l : l; if (a > g_adc_peak) g_adc_peak = a; }
    if (f & 2) {
        mem_write8(addr, (UINT8)l); mem_write8(addr + 1, (UINT8)((UINT16)l >> 8));
        if (f & 1) { mem_write8(addr + 2, (UINT8)r); mem_write8(addr + 3, (UINT8)((UINT16)r >> 8)); }
    } else {
        mem_write8(addr, (UINT8)(((UINT16)l >> 8) ^ 0x80));    /* 8-bit unsigned */
        if (f & 1) mem_write8(addr + 1, (UINT8)(((UINT16)r >> 8) ^ 0x80));
    }
    advance_pos(CH_ADC, frame_bytes(CH_ADC));
    count_sample(CH_ADC);
}

/* One frame from an input (48 kHz, stereo).  FALSE = nothing there (silence). */
static BOOLEAN in_take(int j, INT32 o[2])
{
    o[0] = o[1] = 0;
    if (j == IN_CD ? !g_cables : !g_jack_on[j]) return FALSE;
    if (j != IN_CD) host_audio_in_want(j);              /* keep the host device open while we record from it */
    if (g_in[j].hi >= g_in[j].hn) {
        g_in[j].hn = j == IN_CD ? sb16_rec_tap_take(SB_TAP_CD, g_in[j].hb, 64) : host_audio_in_read(j, g_in[j].hb, 64);
        g_in[j].hi = 0;
        if (!g_in[j].hn) return FALSE;
    }
    o[0] = g_in[j].hb[g_in[j].hi * 2];
    o[1] = g_in[j].hb[g_in[j].hi * 2 + 1];
    g_in[j].hi++;
    return TRUE;
}

/* The codec's record path for one 48 kHz frame: the selector (1Ah) per side → record gain (1Ch).
 * mix = the output mix before the master volume (what «Stereo Mix» records). */
static void adc_input(INT32 mixl, INT32 mixr)
{
    UINT8 sel[2];
    ac97_codec_record_select(&g.codec, &sel[0], &sel[1]);
    INT32 v[8][2];
    UINT8 have = 0;
    INT32 out[2];
    for (int side = 0; side < 2; side++) {
        UINT8 s = sel[side] & 7;
        if (!(have & (1u << s))) {
            have |= (UINT8)(1u << s);
            v[s][0] = v[s][1] = 0;
            switch (s) {
            case 0: {                                       /* Mic: mono, +20 dB boost (0Eh b6) */
                INT32 m[2];
                in_take(IN_MIC, m);
                INT32 mono = (m[0] + m[1]) / 2;
                if (ac97_codec_read(&g.codec, 0x0E) & 0x40) mono *= 10;
                v[s][0] = v[s][1] = mono;
                break;
            }
            case 1: in_take(IN_CD, v[s]); break;
            case 4: in_take(IN_LINE, v[s]); break;
            case 5: v[s][0] = mixl; v[s][1] = mixr; break;
            case 6: v[s][0] = v[s][1] = (mixl + mixr) / 2; break;
            default: break;                                 /* video · aux · phone: nothing connected */
            }
        }
        out[side] = v[s][side];
    }
    { INT32 a = out[0] < 0 ? -out[0] : out[0]; if (a > g_in_peak) g_in_peak = a; }
    UINT32 gl, gr;
    ac97_codec_gain(&g.codec, AC97_GAIN_RECORD, &gl, &gr);
    g.in_sum[0] += ((INT64)out[0] * gl) >> 16;
    g.in_sum[1] += ((INT64)out[1] * gr) >> 16;
    g.in_n++;
}

/* One 48 kHz output frame: step each running channel by its rate, mix. */
static void step_frame(INT32 *ol, INT32 *or_)
{
    INT32 l = 0, r = 0;
    for (int ch = 0; ch < CH_N; ch++) {
        if (!g.running[ch]) continue;
        if (ch == CH_ADC) break;                                      /* after the mix (Stereo Mix records it) */
        UINT32 rate = ch_rate(ch);
        if (!rate) continue;
        BOOLEAN paused = (ch == CH_DAC1 && (g.serial & SE_P1_PAUSE)) || (ch == CH_DAC2 && (g.serial & SE_P2_PAUSE));
        if (!paused) {
            g.acc[ch] += ((UINT64)rate << 32) / AUDIO_RATE;
            while (g.acc[ch] >= (1ull << 32) && g.running[ch]) {
                g.acc[ch] -= 1ull << 32;
                dac_fetch(ch);
            }
        }
        UINT32 fr = (UINT32)(g.acc[ch] >> 16) & 0xFFFF;              /* linear between the last two samples */
        INT32 sl = g.prev[ch][0] + (INT32)(((INT64)(g.curs[ch][0] - g.prev[ch][0]) * fr) >> 16);
        INT32 sr = g.prev[ch][1] + (INT32)(((INT64)(g.curs[ch][1] - g.prev[ch][1]) * fr) >> 16);
        UINT8 vb = ch == CH_DAC1 ? SMP_VOL_D1 : SMP_VOL_D2;          /* SRC volume: 4096 = unity */
        l += (INT32)(((INT64)sl * g.src[vb]) >> 12);
        r += (INT32)(((INT64)sr * g.src[vb + 1]) >> 12);
    }
    UINT32 pl, pr, ml, mr;
    ac97_codec_gain(&g.codec, AC97_GAIN_PCM, &pl, &pr);
    ac97_codec_gain(&g.codec, AC97_GAIN_MASTER, &ml, &mr);
    INT32 mixl = (INT32)(((INT64)l * pl) >> 16), mixr = (INT32)(((INT64)r * pr) >> 16);
    if (g.running[CH_ADC]) {
        UINT32 rate = ch_rate(CH_ADC);
        adc_input(mixl, mixr);
        if (rate) {
            g.acc[CH_ADC] += ((UINT64)rate << 32) / AUDIO_RATE;
            while (g.acc[CH_ADC] >= (1ull << 32) && g.running[CH_ADC]) {
                g.acc[CH_ADC] -= 1ull << 32;
                adc_store();
            }
        }
    }
    *ol = (INT32)(((INT64)mixl * ml) >> 16);
    *or_ = (INT32)(((INT64)mixr * mr) >> 16);
}

/* Bring the channels and the ring up to `now` (G). */
static void catch_up(void)
{
    const UINT64 now = guest_now();
    const UINT64 num = tsc_per_us * 1000000ull;
    if (!num || now <= g_out_t) return;
    BOOLEAN any = g.running[0] || g.running[1] || g.running[2];
    UINT64 slots = (now - g_out_t) / (num / AUDIO_RATE);
    if (!any && slots > RING_FRAMES) {                  /* idle a long time: skip ahead in silence */
        UINT64 skip = slots - RING_FRAMES;
        __atomic_store_n(&g_ring_head, g_ring_head + skip, __ATOMIC_RELEASE);
        g_out_t += (UINT64)(((unsigned __int128)skip * num) / AUDIO_RATE);
    }
    while (g_out_t <= now) {
        INT32 l = 0, r = 0;
        if (any) step_frame(&l, &r);
        {   /* CT5880_LEVEL=1 — the output's peak per second of G (does sound come out at all) */
            static int on = -1; static INT32 peak; static UINT64 n;
            if (on < 0) { const char *e = getenv("CT5880_LEVEL"); on = e && *e == '1'; }
            if (on) {
                INT32 a = l < 0 ? -l : l; if (a > peak) peak = a;
                if (++n >= AUDIO_RATE) {
                    if (any || peak || g_uart_bytes)
                        serial_printf("[CT5880] level peak %d · record peak %d%a (input %d · 0E=%x 1A=%x 1C=%x) · MIDI %d B (1 s)\n",
                                      (INT64)peak, (INT64)g_adc_peak,
                                      (UINT64)(UINTN)(g.running[CH_ADC] ? " (recording)" : ""), (INT64)g_in_peak,
                                      (UINT64)ac97_codec_read(&g.codec, 0x0E), (UINT64)ac97_codec_read(&g.codec, 0x1A),
                                      (UINT64)ac97_codec_read(&g.codec, 0x1C), (INT64)g_uart_bytes);
                    n = 0; peak = 0; g_adc_peak = 0; g_uart_bytes = 0; g_in_peak = 0;
                }
            }
        }
        const UINT64 h = g_ring_head;
        g_ring[h & RING_MASK][0] = clip16(l);
        g_ring[h & RING_MASK][1] = clip16(r);
        __atomic_store_n(&g_ring_head, h + 1, __ATOMIC_RELEASE);
        const UINT64 frc = num % AUDIO_RATE + g_out_frac;
        g_out_t += num / AUDIO_RATE + frc / AUDIO_RATE;
        g_out_frac = frc % AUDIO_RATE;
    }
}

static void ct_tick(void *arg, UINT64 sched) { (void)arg; (void)sched; catch_up(); }

static void timer_urgency(void)
{
    if (g_timer >= 0) timer_set_lazy(g_timer, !(g.running[0] || g.running[1] || g.running[2]));
}

static void ct_render(void *ctx, INT16 *buf, UINT32 frames)
{
    (void)ctx;
    const UINT64 now = guest_now(), lag = gtime_lag_tsc(CT_LAG_US);
    const UINT64 num = tsc_per_us * 1000000ull;
    const UINT64 target_t = now > g_ring_t0 + lag ? now - lag - g_ring_t0 : 0;
    const UINT64 target = num ? (UINT64)(((unsigned __int128)target_t * AUDIO_RATE) / num) : 0;
    const UINT64 slip = (UINT64)CT_SLIP_US * AUDIO_RATE / 1000000u;
    const UINT64 head = __atomic_load_n(&g_ring_head, __ATOMIC_ACQUIRE);
    if (g_rd + slip < target || g_rd > target + slip) g_rd = target;
    for (UINT32 i = 0; i < frames; i++) {
        if (head - g_rd > RING_FRAMES && g_rd < head) g_rd = head - RING_FRAMES;
        if (g_rd < head) { g_hold[0] = g_ring[g_rd & RING_MASK][0]; g_hold[1] = g_ring[g_rd & RING_MASK][1]; g_rd++; }
        else { g_hold[0] = (INT16)(g_hold[0] - g_hold[0] / 64); g_hold[1] = (INT16)(g_hold[1] - g_hold[1] / 64); }
        buf[i * 2u] = g_hold[0];
        buf[i * 2u + 1] = g_hold[1];
    }
}

static void ring_restart(void)
{
    const UINT64 now = guest_now();
    g_ring_t0 = g_out_t = now;
    g_out_frac = 0;
    g_rd = 0;
    __atomic_store_n(&g_ring_head, 0, __ATOMIC_RELEASE);
}

/* ================================================================== */
/* Register file                                                       */
/* ================================================================== */
static UINT32 io_base(void) { return pci_cfg_read32(g_pci->config, PCI_BAR0) & 0xFFC0u; }

static void control_write(UINT32 v)
{
    static const UINT32 en[CH_N] = { C_DAC1_EN, C_DAC2_EN, C_ADC_EN };
    UINT32 old = g.control;
    g.control = v;
    for (int ch = 0; ch < CH_N; ch++) {
        if ((v & en[ch]) && !(old & en[ch])) {          /* 0→1: (re)start — counter reload, buffer from the top */
            g.cur[ch] = g.cnt[ch];
            g.pos[ch] = (frame_regs(ch)[1] >> 16) * 4u;
            if (g.pos[ch] >= buf_bytes(ch)) g.pos[ch] = 0;
            g.acc[ch] = 0;
            g.running[ch] = 1;
            {   static int nlog; if (nlog++ < 24)
                serial_printf("[CT5880] %a start · %d Hz · %a %a · buffer %x +%d B · count %d · serial %x\n",
                              (UINT64)(UINTN)(ch == CH_DAC1 ? "DAC1" : ch == CH_DAC2 ? "DAC2" : "ADC"), (INT64)ch_rate(ch),
                              (UINT64)(UINTN)((fmt(ch) & 2) ? "16-bit" : "8-bit"), (UINT64)(UINTN)((fmt(ch) & 1) ? "stereo" : "mono"),
                              (UINT64)frame_regs(ch)[0], (INT64)buf_bytes(ch), (INT64)g.cnt[ch] + 1, (UINT64)g.serial); }
        } else if (!(v & en[ch])) {
            g.running[ch] = 0;
        }
    }
    timer_urgency();
}

static UINT32 reg_read32(UINT32 o)
{
    switch (o) {
    case R_CONTROL: return g.control;
    case R_STATUS:  return S_ONES | (g.status & ~S_ONES);
    case R_UART:    return 0x00000200u | (uart_txint() ? 0x400u : 0);   /* data 0 · 09h: txrdy · txint */
    case R_MEMPAGE: return g.mempage & 0x0F;
    case R_SRC: {
        /* §src-state — b18:16 = the SRC state machine.  The real chip cycles its states as it walks the channels; drivers
         * sync to them: Linux snd_es1371_codec_read/write wait for state 0 and then for 001b, snd_es1371_src_read for 001b.
         * Held at 001b (as before) the «state 0» wait spun to POLL_COUNT (0xA000) on every codec access — on HV a port
         * exit each, ~80 000/s · 100 % busy for tens of seconds of a Debian boot (12-02).  86Box keeps them 0 (then the
         * 001b wait spins).  Here they alternate 000b / 001b read by read, so each wait ends at its first or second read. */
        static UINT32 phase;
        phase ^= 1;
        return (g.src_reg & ~0x00070000u) | (phase ? 0x00010000u : 0);
    }
    case R_CODEC:   return g.codec_reg;
    case R_LEGACY:  return (g.legacy & 0xFFFF07FDu) | 0x0000F800u;
    case R_CHSTAT:  return g.chstat;
    case R_SERIAL:  return 0xFF800000u | (g.serial & 0x007FFFFFu);
    case R_DAC1CNT: case R_DAC2CNT: case R_ADCCNT: {
        int ch = (int)((o - R_DAC1CNT) >> 2);
        return ((UINT32)g.cur[ch] << 16) | g.cnt[ch];
    }
    default:
        if (o >= R_MEMDATA && o < R_MEMDATA + 16) return g.mem[g.mempage & 0x0F][(o - R_MEMDATA) >> 2];
        return 0xFFFFFFFFu;
    }
}

static void reg_write32(UINT32 o, UINT32 v, UINT32 mask)
{
    UINT32 cur = reg_read32(o);
    UINT32 nv = (cur & ~mask) | (v & mask);
    switch (o) {
    case R_CONTROL: control_write(nv); irq_refresh(); break;
    case R_STATUS:  g.status = (g.status & ~0x00F70000u) | (nv & 0x00F70000u); break;   /* GPIO int en · S/PDIF bits */
    case R_UART:
        if ((mask & 0xFFu) && (g.control & C_UART_EN))
        {   mpu401_sb_midi_out((UINT8)v);                       /* 08h: a byte on the MIDI wire */
            g_uart_bytes++; }
        if (mask & 0x0000FF00u) {                               /* 09h control (write side) */
            g.uart_ctrl = (UINT8)(v >> 8);
            if ((g.uart_ctrl & 3) == 3) g.uart_ctrl = 0;        /* cntrl 11b = software reset */
            irq_refresh();
        }
        break;
    case R_MEMPAGE: g.mempage = nv & 0x0F; break;
    case R_SRC: {
        /* §7.4: address b31:25 · WE b24 · control b22:19 · data b15:0.  A write without WE asks for a read: the
         * data lands in the low word (Linux snd_es1371_src_read).  BUSY (b23) never shows — the RAM is ours. */
        UINT32 a = (nv >> 25) & 0x7F;
        UINT32 ctl = nv & 0x00780000u;
        if (nv & (1u << 24)) { g.src[a] = (UINT16)nv; g.src_reg = (a << 25) | ctl | g.src[a]; }
        /* a read request: the data is in the low word at once — b18:16 come from the read side (§src-state) */
        else g.src_reg = (a << 25) | ctl | g.src[a];
        break;
    }
    case R_CODEC: {
        /* §7.5: PIRD b23 = read · address b22:16 · data b15:0 → RDY b31 with the value */
        UINT8 a = (UINT8)((nv >> 16) & 0x7F);
        if (nv & (1u << 23)) g.codec_reg = (1u << 31) | (1u << 23) | ((UINT32)a << 16) | ac97_codec_read(&g.codec, a);
        else { ac97_codec_write(&g.codec, a, (UINT16)nv); g.codec_reg = (1u << 31) | ((UINT32)a << 16) | (UINT16)nv; }
        break;
    }
    case R_LEGACY: g.legacy = nv; break;                       /* the trap = S2e */
    case R_CHSTAT: g.chstat = nv; break;
    case R_SERIAL: {
        static const UINT32 ien[CH_N] = { SE_P1_INTEN, SE_P2_INTEN, SE_R1_INTEN };
        static const UINT32 sbit[CH_N] = { S_DAC1, S_DAC2, S_ADC };
        UINT32 old = g.serial;
        g.serial = nv & 0x007FFFFFu;
        for (int ch = 0; ch < CH_N; ch++)
            if (!(g.serial & ien[ch]) && (old & ien[ch])) g.status &= ~sbit[ch];   /* «set to zero to clear» */
        irq_refresh();
        break;
    }
    case R_DAC1CNT: case R_DAC2CNT: case R_ADCCNT:
        g.cnt[(o - R_DAC1CNT) >> 2] = (UINT16)nv;
        break;
    default:
        if (o >= R_MEMDATA && o < R_MEMDATA + 16) {
            g.mem[g.mempage & 0x0F][(o - R_MEMDATA) >> 2] = nv;
        }
        break;
    }
}

/* CT5880_TRACE=<n> — the first n register accesses (what a driver waits for) */
static int trace_left(void)
{
    static int n = -1;
    if (n < 0) { const char *e = getenv("CT5880_TRACE"); n = e ? atoi(e) : 0; }
    return n > 0 ? n-- : 0;
}
static UINT32 io_read(UINT16 port, UINT32 size)
{
    catch_up();
    UINT32 o = (UINT32)(port - io_base());
    UINT32 v = reg_read32(o & ~3u) >> (8 * (o & 3));
    v = size >= 4 ? v : (v & ((1u << (8 * size)) - 1));
    if (trace_left()) serial_printf("[CT5880] r%d %x = %x\n", (INT64)size, (UINT64)o, (UINT64)v);
    return v;
}
static void io_write(UINT16 port, UINT32 val, UINT32 size)
{
    catch_up();
    UINT32 o = (UINT32)(port - io_base()), sh = 8 * (o & 3);
    if (trace_left()) serial_printf("[CT5880] w%d %x <- %x\n", (INT64)size, (UINT64)o, (UINT64)val);
    UINT32 mask = (size >= 4 ? 0xFFFFFFFFu : ((1u << (8 * size)) - 1)) << sh;
    reg_write32(o & ~3u, val << sh, mask);
}
static UINT8  rd8 (UINT16 p)             { return (UINT8)io_read(p, 1); }
static UINT16 rd16(UINT16 p)             { return (UINT16)io_read(p, 2); }
static UINT32 rd32(UINT16 p)             { return io_read(p, 4); }
static void   wr8 (UINT16 p, UINT8 v)    { io_write(p, v, 1); }
static void   wr16(UINT16 p, UINT16 v)   { io_write(p, v, 2); }
static void   wr32(UINT16 p, UINT32 v)   { io_write(p, v, 4); }

/* ================================================================== */
/* PCI function                                                        */
/* ================================================================== */
static void cfg_write(pci_device_t *d, UINT8 reg, UINT8 old_val, UINT8 new_val)
{
    (void)old_val;
    if (reg == 0x40) {                                  /* SUBSYSID_WEN: EAh opens 2Ch-2Fh, always reads 00h */
        g.subsys_wen = new_val == 0xEA;
        for (UINT8 r = 0x2C; r < 0x30; r++) pci_set_writable(d, r, g.subsys_wen ? 0xFF : 0x00);
        d->config[0x40] = 0;
    }
}

static void ct_reset(void)
{
    UINT32 bar = g_pci ? pci_cfg_read32(g_pci->config, PCI_BAR0) : 0;
    (void)bar;
    for (UINTN i = 0; i < sizeof g; i++) ((UINT8 *)&g)[i] = 0;
    g.status = 0xC0;                                    /* voice bits read 11b at reset (7F080EC0h) */
    g.legacy = 0x0000F800u;
    ac97_codec_init(&g.codec, AC97_CODEC_STAC9708);
}

/* ================================================================== */
/* Snapshot                                                            */
/* ================================================================== */
static UINT32 snap_size(void) { return (UINT32)sizeof g; }
static void snap_save(void *buf)
{
    catch_up();
    const UINT8 *s = (const UINT8 *)&g;
    for (UINTN i = 0; i < sizeof g; i++) ((UINT8 *)buf)[i] = s[i];
}
static EFI_STATUS snap_load(const void *buf, UINT32 size)
{
    if (size != sizeof g) return EFI_COMPROMISED_DATA;
    for (int j = 0; j < IN_N; j++) g_in[j].hn = g_in[j].hi = 0;
    UINT8 *d = (UINT8 *)&g;
    for (UINTN i = 0; i < sizeof g; i++) d[i] = ((const UINT8 *)buf)[i];
    ring_restart();
    timer_urgency();
    return EFI_SUCCESS;                                 /* the pin level is pci_irq's own snapshot */
}
static snapshot_device_ops_t k_snap = {
    .name = "ct5880", .magic = 0x30383543U /* 'C580' */, .version = 2,
    .size = snap_size, .save = snap_save, .load = snap_load,
};

static BOOLEAN g_present;
BOOLEAN ct5880_present(void) { return g_present; }
BOOLEAN ct5880_has_cd(void)  { return g_present && g_cables; }

void ct5880_cd_gain_q16(UINT32 out[2])
{
    UINT32 cl, cr, ml, mr;
    ac97_codec_gain(&g.codec, AC97_GAIN_CD, &cl, &cr);
    ac97_codec_gain(&g.codec, AC97_GAIN_MASTER, &ml, &mr);
    out[0] = (UINT32)(((UINT64)cl * ml) >> 16);
    out[1] = (UINT32)(((UINT64)cr * mr) >> 16);
}

void ct5880_connect(BOOLEAN cables, const char *mic_in, const char *line_in)
{
    if (!g_present) return;
    g_cables = cables;
    if (cables) {
        host_audio_in_config(HOST_IN_MIC, mic_in);
        host_audio_in_config(HOST_IN_LINE, line_in);
    }
    for (int j = 0; j < HOST_IN_JACKS; j++) g_jack_on[j] = cables && host_audio_in_plugged(j);
    serial_printf("[CT5880] inputs: %a · Mic In %a · Line In %a\n",
                  (UINT64)(UINTN)(cables ? "CD + jacks" : "none (a Blaster has the cables)"),
                  (UINT64)(UINTN)(cables && mic_in ? mic_in : "none"), (UINT64)(UINTN)(cables && line_in ? line_in : "none"));
}

void ct5880_init(void)
{
    pci_device_t *parent = machine_pci_slot_parent();
    g_pci = pci_add_device_behind(parent, 0x0A, 0);     /* GA-8IRX: the on-board CT5880 at hub-bus 0Ah (§ga8irx-wire) */
    if (!g_pci) { serial_print("[CT5880] PCI table full\n"); return; }
    UINT8 *c = g_pci->config;
    pci_cfg_write16(c, PCI_VENDOR_ID, 0x1274);
    pci_cfg_write16(c, PCI_DEVICE_ID, 0x5880);
    pci_cfg_write16(c, PCI_STATUS, 0x0410);             /* «x610h»: capabilities · DEVSEL medium */
    c[PCI_REVISION_ID] = CT_REV;
    pci_cfg_write16(c, PCI_CLASS_DEVICE, 0x0401);       /* multimedia audio */
    c[PCI_CLASS_PROG] = 0x00;
    pci_cfg_write16(c, PCI_SUBSYSTEM_VENDOR, 0x1274);   /* reset values — the board BIOS may program its own (40h = EAh) */
    pci_cfg_write16(c, PCI_SUBSYSTEM_ID, 0x1371);
    c[0x34] = 0xDC;
    c[PCI_INTERRUPT_PIN] = 0x01;
    c[PCI_MIN_GNT] = 0x0C;
    c[PCI_MAX_LAT] = 0x80;
    c[0xDC] = 0x01; c[0xDD] = 0x00;                     /* PM capability, last */
    pci_cfg_write16(c, 0xDE, 0x6C31);                   /* PMC */
    pci_set_writable(g_pci, 0xE0, 0x03);                /* PMCSR power state */
    pci_set_writable(g_pci, 0x40, 0xFF);
    pci_set_writable(g_pci, PCI_COMMAND, PCI_CMD_IO | PCI_CMD_BUS_MASTER);
    pci_set_writable(g_pci, 0x05, 0x01);                /* SERR# enable */
    pci_set_writable(g_pci, PCI_LATENCY_TIMER, 0xFF);
    pci_set_writable(g_pci, PCI_INTERRUPT_LINE, 0xFF);
    g_pci->write_cb = cfg_write;

    /* BAR0: I/O, 64 bytes (§6 «31:6 base · 5:1 zero · 0 one») — the sizing read-back comes from the writable mask */
    c[PCI_BAR0] = 0x01;
    pci_set_writable(g_pci, PCI_BAR0, 0xC0);
    pci_set_writable(g_pci, PCI_BAR0 + 1, 0xFF);
    {   UINT8 hi = machine_get()->ide_bmiba_decodes_16bit ? 0x00 : 0xFF;   /* §usb-ctl — the same rule as the other I/O BARs */
        pci_set_writable(g_pci, PCI_BAR0 + 2, hi);
        pci_set_writable(g_pci, PCI_BAR0 + 3, hi); }
    pci_register_io_bar(g_pci, 0, CT_IO_BYTES);
    pci_bar_set_read8(g_pci, 0, rd8);    pci_bar_set_write8(g_pci, 0, wr8);
    pci_bar_set_read16(g_pci, 0, rd16);  pci_bar_set_write16(g_pci, 0, wr16);
    pci_bar_set_read32(g_pci, 0, rd32);  pci_bar_set_write32(g_pci, 0, wr32);

    ct_reset();
    ring_restart();
    g_timer = timer_register_bsp(ct_tick, NULL, 1000);
    timer_urgency();
    if (audio_register_source(ct_render, NULL, AUDIO_GAIN_UNITY) < 0) serial_print("[CT5880] ★ no audio source slot left\n");
    snapshot_register(&k_snap);
    ac97_codec_selftest();
    g_present = TRUE;
    serial_print("[CT5880] on-board audio at hub-bus 0Ah (1274:5880 · STAC9708 codec)\n");
}
