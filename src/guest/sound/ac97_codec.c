/*
 * AC'97 codec — register model of the STAC9708 (DESIGN-P4-CLASS §7B · S1).
 *
 * Sources (see ac97_codec.h): STAC9708/11 preliminary data sheet 1998-10-02
 * Table 8 + §4.4 for which bits exist, their defaults and the read-only words;
 * AC'97 rev 2.2 for the shared semantics (§5.7 register rules).  86Box
 * snd_ac97_codec.c has a STAC9708 entry — read as a second opinion only, it is
 * not the source of these values.
 *
 * ── 표와 본문이 엇갈리는 줄 (데이터시트 · 기록) ─────────────────────────────
 *  · 04h: Table 8 은 «Surround DAC» 줄에 GL/GR 5 비트 · 8808h · §4.4.4 는 04h 를
 *    «Analog Mixer Input Gain» 묶음에 넣는다 (8808h) — 그런데 §4.4.2 본문은 «register
 *    04h controls the surround stereo DAC_OUT volume» 라 하고 기본값은 38h 에 준다.
 *    → 04h = 입력 이득 꼴 (표·§4.4.4 둘이 같음) · 38h = DAC_OUT 볼륨 (표 · AC'97 2.2 의
 *    Surround Master 38h).
 *  · 2Ah: 표 기본값 0000h 인데 §4.4.12 는 SDAC (b7) 를 «surround DACs ready» 읽기 전용
 *    비트라 한다.  → 켜져 있으면 1 (본문 · AC'97 2.2 의 SDAC ready 와 같다).  드라이버가
 *    이 비트를 기다리면 0 으로는 영영 안 끝난다.
 *  · 02h/06h/38h: 표는 Mx4…Mx0 다섯 비트, §4.4.2 본문은 Mx5…Mx0.  → 다섯 비트 · 여섯째 비트를
 *    쓰면 AC'97 2.2 §5.7 규칙대로 그 칸을 11111 (최대 감쇠) 로 읽힌다.
 */

#include "guest/sound/ac97_codec.h"
#include "tools/serial.h"
#include "tools/debug/config.h"   /* DEBUG_MODE — the self test */

/* Per register: which bits a write keeps, the reset value.  Index = register / 2.  A register not listed is not
 * implemented: it reads 0 and ignores writes (AC'97 2.2 §5.7). */
typedef struct { UINT8 idx; UINT16 mask; UINT16 def; UINT8 vol6; } reg_def_t;

static const reg_def_t k_stac9708[] = {
    /* idx   mask     default  6-bit rule (fields at 12:8 / 4:0) */
    { 0x02, 0x9F1F, 0x8000, 1 },     /* Master (LINE_OUT) */
    { 0x04, 0x9F1F, 0x8808, 0 },     /* «Surround DAC» input gain (see the note above) */
    { 0x06, 0x801F, 0x8000, 1 },     /* Master mono */
    { 0x0A, 0x801E, 0x0000, 0 },     /* PC_BEEP — PV3..PV0 at 4:1 (§4.4.3: default 0000h or 8000h; the table says 0000h) */
    { 0x0C, 0x801F, 0x8008, 0 },     /* Phone */
    { 0x0E, 0x805F, 0x8008, 0 },     /* Mic — b6 = +20 dB */
    { 0x10, 0x9F1F, 0x8808, 0 },     /* Line In */
    { 0x12, 0x9F1F, 0x8808, 0 },     /* CD */
    { 0x14, 0x9F1F, 0x8808, 0 },     /* Video */
    { 0x16, 0x9F1F, 0x8808, 0 },     /* Aux */
    { 0x18, 0x9F1F, 0x8808, 0 },     /* PCM out */
    { 0x1A, 0x0707, 0x0000, 0 },     /* Record select */
    { 0x1C, 0x8F0F, 0x8000, 0 },     /* Record gain */
    { 0x20, 0x2380, 0x0000, 0 },     /* General purpose: 3D b13 · MIX b9 · MS b8 · LPBK b7 */
    { 0x22, 0x000F, 0x0000, 0 },     /* 3D control: DPR1:0 b3:2 · DP1:0 b1:0 */
    { 0x26, 0xFF00, 0x0000, 0 },     /* Powerdown: EAPD + PR6..PR0 (the low byte is status — read side) */
    { 0x2A, 0x1000, 0x0000, 0 },     /* Extended audio status: PWD b12 (SDAC ready b7 — read side) */
    { 0x38, 0x9F9F, 0x8080, 1 },     /* Surround DAC_OUT volume: mute b15 / b7 per side */
    { 0x6C, 0x0003, 0x0000, 0 },     /* Analog special: DAC −6 dB b1 · ADC −6 dB b0 */
    { 0x74, 0x0003, 0x0000, 0 },     /* Multi-channel: MC1:0 */
};

static const reg_def_t *find_def(const ac97_codec_t *c, UINT8 index)
{
    (void)c;                                     /* one model today */
    for (UINTN i = 0; i < sizeof k_stac9708 / sizeof k_stac9708[0]; i++)
        if (k_stac9708[i].idx == index) return &k_stac9708[i];
    return (const reg_def_t *)0;
}

void ac97_codec_reset(ac97_codec_t *c)
{
    for (UINTN i = 0; i < AC97_REGS; i++) c->reg[i] = 0;
    for (UINTN i = 0; i < sizeof k_stac9708 / sizeof k_stac9708[0]; i++)
        c->reg[k_stac9708[i].idx >> 1] = k_stac9708[i].def;
}

void ac97_codec_init(ac97_codec_t *c, ac97_codec_model_t model)
{
    c->model = model;
    ac97_codec_reset(c);
}

UINT16 ac97_codec_read(const ac97_codec_t *c, UINT8 index)
{
    if (index & 1) return 0;
    switch (index) {
    case 0x00: return 0x6940;                    /* Reset: SE 26 (SS3D) · 18-bit DAC/ADC — Table 8 */
    case 0x26: {                                 /* the low byte is «ready» status: REF b3 · ANL b2 · DAC b1 · ADC b0 */
        UINT16 v = c->reg[0x26 >> 1];
        UINT16 st = 0;
        if (!(v & 0x0100)) st |= 0x0001;         /* PR0 = ADC power-down */
        if (!(v & 0x0200)) st |= 0x0002;         /* PR1 = DAC */
        if (!(v & 0x0400)) st |= 0x0004;         /* PR2 = analog mixer */
        if (!(v & 0x0800)) st |= 0x0008;         /* PR3 = Vref */
        return (UINT16)(v | st);
    }
    case 0x28: return 0x0080;                    /* Extended Audio ID: primary codec (ID1:0 = 00) · SDAC */
    case 0x2A: {                                 /* PWD b12 as written · SDAC ready b7 unless powered down */
        UINT16 v = c->reg[0x2A >> 1];
        return (UINT16)(v | ((v & 0x1000) ? 0 : 0x0080));
    }
    case 0x7C: return 0x8384;                    /* Vendor ID1 «SI» … */
    case 0x7E: return 0x7608;                    /* … «L» + 08h = STAC9708/11 (§4.4.14) */
    default:   return find_def(c, index) ? c->reg[index >> 1] : 0;
    }
}

void ac97_codec_write(ac97_codec_t *c, UINT8 index, UINT16 val)
{
    if (index & 1) return;
    if (index == 0x00) { ac97_codec_reset(c); return; }      /* «Writing any value … performs a register reset» */
    const reg_def_t *d = find_def(c, index);
    if (!d) return;                                          /* read-only or not implemented */
    if (d->vol6) {
        /* AC'97 2.2 §5.7: a 5-bit level field written with its sixth bit set reads back as 11111. */
        if (val & 0x2000) val = (UINT16)((val & ~0x3F00) | 0x1F00);
        if (val & 0x0020) val = (UINT16)((val & ~0x003F) | 0x001F);
    }
    c->reg[index >> 1] = (UINT16)(val & d->mask);
}

/* ---- the analog paths ---- */

/* 10^(dB/20) in Q16 for a level in tenths of a dB that is a multiple of 1.5 dB (every AC'97 step is): whole 6 dB
 * steps as ×2 / ÷2 (6.02 dB — 0.3 % per step, a mixer gain), the rest from a 1.5 dB table. */
static UINT32 db_to_q16(INT32 tenth_db)
{
    static const UINT32 k15[7] = { 39041, 46396, 55142, 65536, 77890, 92572, 110022 };   /* −4.5 … +4.5 dB */
    INT32 t = tenth_db;
    UINT64 g = 65536;
    while (t >= 60)  { g *= 2; t -= 60; }
    while (t <= -60) { g /= 2; t += 60; }
    INT32 k = t / 15;                            /* −3 … 3 */
    return (UINT32)(g * k15[k + 3] / 65536);
}

/* attenuation field (0 = 0 dB, each step −1.5 dB) */
static UINT32 att(UINT16 field) { return db_to_q16(-(INT32)field * 15); }
/* gain field (8 = 0 dB, 0 = +12 dB, each step −1.5 dB) */
static UINT32 gain(UINT16 field) { return db_to_q16((8 - (INT32)field) * 15); }

void ac97_codec_gain(const ac97_codec_t *c, ac97_gain_t which, UINT32 *l, UINT32 *r)
{
    UINT16 v;
    *l = *r = 0;
    switch (which) {
    case AC97_GAIN_MASTER:
        v = c->reg[0x02 >> 1];
        if (!(v & 0x8000)) { *l = att((v >> 8) & 0x1F); *r = att(v & 0x1F); }
        break;
    case AC97_GAIN_SURROUND:
        v = c->reg[0x38 >> 1];
        if (!(v & 0x8000)) *l = att((v >> 8) & 0x1F);
        if (!(v & 0x0080)) *r = att(v & 0x1F);
        break;
    case AC97_GAIN_PCM: case AC97_GAIN_CD: case AC97_GAIN_LINE: case AC97_GAIN_AUX: {
        UINT8 idx = which == AC97_GAIN_PCM ? 0x18 : which == AC97_GAIN_CD ? 0x12 : which == AC97_GAIN_LINE ? 0x10 : 0x16;
        v = c->reg[idx >> 1];
        if (!(v & 0x8000)) { *l = gain((v >> 8) & 0x1F); *r = gain(v & 0x1F); }
        break;
    }
    case AC97_GAIN_MIC:
        v = c->reg[0x0E >> 1];
        if (!(v & 0x8000)) { *l = gain(v & 0x1F); if (v & 0x0040) *l = (UINT32)((UINT64)*l * 655360 / 65536); *r = *l; }
        break;
    case AC97_GAIN_RECORD:
        v = c->reg[0x1C >> 1];                   /* 0 = 0 dB, each step +1.5 dB (0Fh = +22.5 dB) */
        if (!(v & 0x8000)) { *l = db_to_q16(((v >> 8) & 0x0F) * 15); *r = db_to_q16((v & 0x0F) * 15); }
        break;
    }
    /* Analog special 6Ch: DAC −6 dB applies to the DAC paths. */
    if ((which == AC97_GAIN_PCM || which == AC97_GAIN_SURROUND) && (c->reg[0x6C >> 1] & 0x0002)) { *l /= 2; *r /= 2; }
}

void ac97_codec_record_select(const ac97_codec_t *c, UINT8 *left, UINT8 *right)
{
    UINT16 v = c->reg[0x1A >> 1];
    *left = (UINT8)((v >> 8) & 7);
    *right = (UINT8)(v & 7);
}

UINT32 ac97_codec_dac_rate(const ac97_codec_t *c) { (void)c; return 48000; }

/* ---- snapshot ---- */
void ac97_codec_snap_save(const ac97_codec_t *c, UINT8 *out)
{
    for (UINTN i = 0; i < AC97_REGS; i++) { out[2 * i] = (UINT8)c->reg[i]; out[2 * i + 1] = (UINT8)(c->reg[i] >> 8); }
}
EFI_STATUS ac97_codec_snap_load(ac97_codec_t *c, const UINT8 *in)
{
    for (UINTN i = 0; i < AC97_REGS; i++) c->reg[i] = (UINT16)(in[2 * i] | ((UINT16)in[2 * i + 1] << 8));
    return EFI_SUCCESS;
}

/* ---- self test (debug builds) ---- */
void ac97_codec_selftest(void)
{
#if DEBUG_MODE >= 1
    static ac97_codec_t c;
    int pass = 0, fail = 0;
#define CHECK(name, cond) do { if (cond) pass++; else { fail++; serial_printf("[AC97-SELFTEST] %a: FAIL\n", (UINT64)(UINTN)(name)); } } while (0)
    ac97_codec_init(&c, AC97_CODEC_STAC9708);
    CHECK("reset id 6940",      ac97_codec_read(&c, 0x00) == 0x6940);
    CHECK("vendor 8384:7608",   ac97_codec_read(&c, 0x7C) == 0x8384 && ac97_codec_read(&c, 0x7E) == 0x7608);
    CHECK("defaults",           ac97_codec_read(&c, 0x02) == 0x8000 && ac97_codec_read(&c, 0x18) == 0x8808
                                && ac97_codec_read(&c, 0x0E) == 0x8008 && ac97_codec_read(&c, 0x38) == 0x8080);
    CHECK("ext id = SDAC only (no VRA)", ac97_codec_read(&c, 0x28) == 0x0080);
    CHECK("powerdown ready 000F",        ac97_codec_read(&c, 0x26) == 0x000F);
    ac97_codec_write(&c, 0x26, 0x0300);                      /* ADC + DAC down */
    CHECK("powerdown status follows PR", ac97_codec_read(&c, 0x26) == 0x030C);
    ac97_codec_write(&c, 0x02, 0x3F3F);                      /* sixth bit set both sides */
    CHECK("6-bit rule → 1F1F",  ac97_codec_read(&c, 0x02) == 0x1F1F);
    ac97_codec_write(&c, 0x18, 0xFFFF);
    CHECK("PCM mask 9F1F",      ac97_codec_read(&c, 0x18) == 0x9F1F);
    ac97_codec_write(&c, 0x7C, 0x1234);
    CHECK("vendor id RO",       ac97_codec_read(&c, 0x7C) == 0x8384);
    CHECK("unimplemented = 0",  ac97_codec_read(&c, 0x2C) == 0 && ac97_codec_read(&c, 0x5A) == 0);
    ac97_codec_write(&c, 0x2A, 0x1000);
    CHECK("SDAC ready drops with PWD", ac97_codec_read(&c, 0x2A) == 0x1000);
    ac97_codec_write(&c, 0x00, 0x0000);
    CHECK("reset write → defaults",    ac97_codec_read(&c, 0x02) == 0x8000 && ac97_codec_read(&c, 0x26) == 0x000F);
    {   UINT32 l, r;
        ac97_codec_write(&c, 0x18, 0x0808);                  /* PCM 0 dB unmuted */
        ac97_codec_gain(&c, AC97_GAIN_PCM, &l, &r);
        CHECK("PCM 0 dB = 65536",    l == 65536 && r == 65536);
        ac97_codec_write(&c, 0x02, 0x0004);                  /* master L 0 dB · R −6 dB */
        ac97_codec_gain(&c, AC97_GAIN_MASTER, &l, &r);
        CHECK("master −6 dB ≈ ½",    l == 65536 && r > 32700 && r < 32900);
        ac97_codec_write(&c, 0x02, 0x8000);
        ac97_codec_gain(&c, AC97_GAIN_MASTER, &l, &r);
        CHECK("mute = 0",            l == 0 && r == 0);
    }
#undef CHECK
    serial_printf("[AC97-SELFTEST] total: %d PASS / %d FAIL\n", (INT64)pass, (INT64)fail);
#endif
}
