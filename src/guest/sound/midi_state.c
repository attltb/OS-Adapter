/*
 * midi_state.c — MIDI 와이어 채널 상태의 그림자.  근거와 규약은 midi_state.h.
 */
#include "guest/sound/midi_state.h"
#include "tools/selfcheck.h"
#include "tools/serial.h"
#include "tools/snapshot.h"

#define MIDI_CH   16
#define MIDI_NCC  10

/* 복원할 컨트롤러.  «소리를 정하는» 것만 고른다 — 전부(128개)를 실으면 페이로드도
 * 복원 버스트도 커지고, 대부분은 게스트가 건드린 적 없는 기본값이다.
 * 뱅크(0/32)가 먼저 오는 것이 중요하다: 복원 순서에서 프로그램보다 앞서야 뱅크가
 * 적용된다. */
static const UINT8 kCC[MIDI_NCC] = {
    0,   /* Bank Select MSB   */
    32,  /* Bank Select LSB   */
    1,   /* Modulation        */
    7,   /* Channel Volume    */
    10,  /* Pan               */
    11,  /* Expression        */
    64,  /* Sustain pedal     */
    65,  /* Portamento on/off */
    91,  /* Reverb send       */
    93,  /* Chorus send       */
};

#pragma pack(push, 1)
typedef struct {
    UINT8  program[MIDI_CH];
    UINT8  cc[MIDI_CH][MIDI_NCC];
    UINT16 cc_seen[MIDI_CH];      /* bit i = kCC[i] 를 게스트가 썼다 */
    UINT16 bend[MIDI_CH];         /* 14 비트, 8192 = 중앙 */
    UINT16 prog_seen;             /* bit ch */
    UINT16 bend_seen;             /* bit ch */
} midi_state_snap_t;
#pragma pack(pop)
_Static_assert(sizeof(midi_state_snap_t) == 244, "MIDI state payload must be 244 bytes");

static midi_state_snap_t st;

/* 파서 상태.  ★게스트 쓰기 경로(vCPU) 단독이라 락이 없다. */
static struct {
    UINT8   status;      /* 러닝 스테이터스, 0 = 없음 */
    UINT8   data[2];
    UINT8   have;
    BOOLEAN in_sysex;
} pr;

static UINT8 data_len(UINT8 status)
{
    switch (status & 0xF0) {
    case 0xC0: case 0xD0: return 1;   /* Program Change, Channel Pressure */
    default:              return 2;
    }
}

static void apply(void)
{
    UINT8 ch = pr.status & 0x0F;
    UINT8 d0 = pr.data[0], d1 = pr.data[1];

    switch (pr.status & 0xF0) {
    case 0xB0:                                  /* Control Change */
        for (UINT8 i = 0; i < MIDI_NCC; i++)
            if (kCC[i] == d0) {
                st.cc[ch][i]   = d1;
                st.cc_seen[ch] |= (UINT16)(1u << i);
                break;
            }
        break;
    case 0xC0:                                  /* Program Change */
        st.program[ch] = d0;
        st.prog_seen  |= (UINT16)(1u << ch);
        break;
    case 0xE0:                                  /* Pitch Bend */
        st.bend[ch]    = (UINT16)((UINT16)d0 | ((UINT16)d1 << 7));
        st.bend_seen  |= (UINT16)(1u << ch);
        break;
    default: break;                             /* 노트·애프터터치는 «울리는 것» — 안 담는다 */
    }
}

void midi_state_feed(UINT8 b)
{
    /* 시스템 실시간(0xF8~0xFF)은 아무 데나 끼어들 수 있고 러닝 스테이터스도
     * SysEx 도 건드리지 않는다 (MIDI 규격). */
    if (b >= 0xF8) return;

    if (b == 0xF0) { pr.in_sysex = TRUE;  pr.status = 0; pr.have = 0; return; }
    if (b == 0xF7) { pr.in_sysex = FALSE; return; }
    if (pr.in_sysex) {
        if (b >= 0x80) pr.in_sysex = FALSE;     /* 다른 스테이터스가 SysEx 를 끊는다 */
        else           return;
    }

    if (b >= 0x80) {
        if (b >= 0xF0) { pr.status = 0; pr.have = 0; return; }  /* 시스템 커먼: 러닝 취소 */
        pr.status = b;
        pr.have   = 0;
        return;
    }

    if (!pr.status) return;                     /* 러닝 스테이터스 없음 — 버린다 */
    if (pr.have < 2) pr.data[pr.have] = b;
    pr.have++;
    if (pr.have >= data_len(pr.status)) {
        apply();
        pr.have = 0;                            /* 러닝 스테이터스는 살아 있다 */
    }
}

void midi_state_reset(void)
{
    for (UINTN i = 0; i < sizeof st; i++) ((UINT8 *)&st)[i] = 0;
    for (UINT8 c = 0; c < MIDI_CH; c++) st.bend[c] = 8192;   /* 중앙 */
    pr.status = 0; pr.have = 0; pr.in_sysex = FALSE;
}

UINT32 midi_state_bytes(void) { return (UINT32)sizeof(midi_state_snap_t); }

void midi_state_save(void *buf)
{
    UINT8 *d = (UINT8 *)buf;
    const UINT8 *s = (const UINT8 *)&st;
    for (UINTN i = 0; i < sizeof st; i++) d[i] = s[i];
}

void midi_state_load(const void *buf, UINT32 size, midi_state_emit_t emit)
{
    if (size < sizeof(midi_state_snap_t)) {     /* 옛 페이로드 — 실린 게 없다 */
        midi_state_reset();
        return;
    }
    UINT8 *d = (UINT8 *)&st;
    const UINT8 *s = (const UINT8 *)buf;
    for (UINTN i = 0; i < sizeof st; i++) d[i] = s[i];
    pr.status = 0; pr.have = 0; pr.in_sysex = FALSE;

    if (!emit) return;

    /* 몇 채널을 되돌리는지 한 줄 — 「상태가 왕복을 건넜나」의 직접 증거.
     * 스냅샷 로드는 드문 사건이지만 계측 게이트를 따른다. */
    if (selfcheck_on()) {
        UINT32 np = 0, nc = 0;
        for (UINT8 c = 0; c < MIDI_CH; c++) {
            if (st.prog_seen & (1u << c)) np++;
            for (UINT8 i = 0; i < MIDI_NCC; i++)
                if (st.cc_seen[c] & (1u << i)) nc++;
        }
        serial_printf("[midi-state] 복원: 프로그램 %d 채널, 컨트롤러 %d 개\n",
                      (INT64)np, (INT64)nc);
    }

    for (UINT8 ch = 0; ch < MIDI_CH; ch++) {
        /* ★먼저 정리한다.  로드 순간 울리고 있던 노트는 «복원» 하면 안 된다 —
         * 되살리면 끄는 사람이 없어 영원히 울린다.  실기 시퀀서의 상태 덤프도
         * 같은 순서(끄고 → 세팅)로 한다. */
        emit((UINT8)(0xB0 | ch)); emit(120); emit(0);   /* All Sound Off  */
        emit((UINT8)(0xB0 | ch)); emit(123); emit(0);   /* All Notes Off  */

        /* 게스트가 «건드린 것만» 되돌린다.  안 건드린 채널에 기본값을 밀어 넣으면
         * 그건 복원이 아니라 우리가 만든 상태다. */
        for (UINT8 i = 0; i < MIDI_NCC; i++)
            if (st.cc_seen[ch] & (1u << i)) {           /* 뱅크(0/32)가 배열 앞이라 먼저 나간다 */
                emit((UINT8)(0xB0 | ch)); emit(kCC[i]); emit(st.cc[ch][i]);
            }
        if (st.prog_seen & (1u << ch)) {                /* 뱅크 뒤에 와야 적용된다 */
            emit((UINT8)(0xC0 | ch)); emit(st.program[ch]);
        }
        if (st.bend_seen & (1u << ch)) {
            emit((UINT8)(0xE0 | ch));
            emit((UINT8)(st.bend[ch] & 0x7F));
            emit((UINT8)((st.bend[ch] >> 7) & 0x7F));
        }
    }
}

/* ================================================================== */
/* 스냅샷 — 독립 모듈 (근거는 mpu401_init 의 등록 주석)                 */
/* ================================================================== */

static UINT32 midi_state_snap_size(void) { return (UINT32)sizeof(midi_state_snap_t); }
static void   midi_state_snap_save(void *buf) { midi_state_save(buf); }

static EFI_STATUS midi_state_snap_load(const void *buf, UINT32 size)
{
    if (size != sizeof(midi_state_snap_t)) return EFI_INVALID_PARAMETER;
    midi_state_load(buf, size, midi_state_wire_emit);
    return EFI_SUCCESS;
}

static snapshot_device_ops_t midi_state_snap_ops = {
    .name        = "midiw",              /* MIDI wire state */
    .magic       = 0x5749444DU,          /* 'MIDW' */
    .version     = 1,
    .size        = midi_state_snap_size,
    .fingerprint = (UINT32 (*)(void))0,
    .save        = midi_state_snap_save,
    .load        = midi_state_snap_load,
};

void midi_state_snapshot_register(void) { snapshot_register(&midi_state_snap_ops); }
