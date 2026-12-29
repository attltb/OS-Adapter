/*
 * osa_snap_pit — 8254 PIT 를 «OS Adapter 페이로드 레이아웃» 으로
 *
 * 정본 레이아웃 = OS-Adapter/src/guest/pit/pit.c §pit-snap-8254.
 * 칩 헤더 8 바이트 + 카운터 3 × 22 바이트 (총 74).
 *
 * ★대상은 «fast PIT»(pit_fast.c) 다.  486 이상은 machine_common_init 이
 * PIT_8254_FAST 를 고르므로 우리 머신(p65up5, Pentium Pro)은 항상 이쪽이다.
 * classic PIT(pit.c) 는 구조가 달라 별도 매핑이 필요하고, 지금은 경고만 한다.
 *
 * ★타이머 위상이 공짜로 따라온다.  fast PIT 의 카운터 값은 그 카운터
 * pc_timer_t 의 «남은 시간 / pit_const» 다(pitf_read_timer).  즉 count 는
 * 파생값이 아니라 타이머 위상 그 자체의 다른 표현이라, 아키텍처 count 하나만
 * 실으면 로드 때 timer_set_delay_u64 로 위상을 정확히 되세울 수 있다.
 * 호스트 시간 단위를 스냅샷에 넣지 않고도 결정적 재개가 되는 이유다.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include <86box/86box.h>
#include <86box/device.h>
#include <86box/io.h>
#include <86box/ppi.h>
#include <86box/sound.h>   /* speakon — ppispeakon 과 짝으로 세운다 */
#include <86box/timer.h>
#include <86box/pit.h>
#include <86box/pit_fast.h>
#include <86box/osa_snap.h>

#pragma pack(push, 1)
typedef struct {
    uint8_t  mode;
    uint8_t  access;        /* 0=latch, 1=lo, 2=hi, 3=lo/hi */
    uint8_t  bcd;
    uint8_t  gate;
    uint8_t  out;
    uint8_t  latched;
    uint8_t  status_pending;
    uint8_t  latched_status;
    uint8_t  wr_phase;
    uint8_t  rd_phase;
    uint8_t  wr_latch_lo;
    uint8_t  running;
    uint8_t  awaiting_count;
    uint8_t  null_count;
    uint16_t latched_value;
    uint16_t count;
    uint32_t reload;
} osa_pit_ctr_t;

typedef struct {
    uint8_t       ctrl;
    /* OS Adapter 쪽이 ch0 의 사이클 위상을 담는 자리.  86Box 는 TSC 앵커 모델이
     * 아니라 채우지 않는다 — 0 이면 «없음» 이고 상대는 옛 유도로 폴백한다. */
    uint8_t       ch0_phase_valid;
    /* ★포트 0x61(System Control Port B)의 쓰기 래치.  8254 가 아니지만 여기에
     * 있는 이유: 이 바이트가 **PIT 카운터 2 의 GATE(bit0)** 와 스피커 드라이브
     * (bit1)를 만든다.  8254 페이로드 밖에 두면 스피커 상태를 실을 자리가 양축
     * 어디에도 없어진다 — 실제로 그래서 없었다.
     *   0 은 «전부 꺼짐» 이라는 합법값이라 «필드 없음» 의 센티넬로 못 쓴다.
     *   그래서 valid 플래그를 따로 둔다 (ATA pio_words_left 에서 데인 자리). */
    uint8_t       port61_valid;
    uint8_t       port61;      /* 게스트가 0x61 에 쓴 값 (하위 4비트가 유효) */
    uint32_t      ch0_elapsed_tsc;   /* OS Adapter 전용 — 86Box 는 0 */
    osa_pit_ctr_t ctr[3];
} osa_pit_t;
#pragma pack(pop)

_Static_assert(sizeof(osa_pit_ctr_t) == 22, "PIT counter record must be 22 bytes");
_Static_assert(sizeof(osa_pit_t) == 74, "PIT payload must be 74 bytes");

static uint32_t
osa_pit_size(void)
{
    return (uint32_t) sizeof(osa_pit_t);
}

/* fast PIT 인지.  pit_devs[0] 는 머신이 고른 구현의 vtable 이다. */
static pitf_t *
osa_pit_fast(void)
{
    if (pit_devs[0].get_count != pit_fast_intf.get_count)
        return NULL;
    return (pitf_t *) pit_devs[0].data;
}

static void
osa_pit_save(void *buf)
{
    osa_pit_t *s = (osa_pit_t *) buf;
    memset(s, 0, sizeof(*s));

    /* 0x61 래치.  port_6x_write 가 `ppi.pb = (ppi.pb & 0x10) | (val & 0x0f)` 로
     * 넣어 두므로 하위 4비트가 게스트가 쓴 값 그대로다.  PIT 유무와 무관하게
     * 싣는다 — 이게 스피커가 울리고 있는지의 원장이다. */
    s->port61_valid = 1;
    s->port61       = (uint8_t) (ppi.pb & 0x0f);

    pitf_t *pit = osa_pit_fast();
    if (!pit) {
        pclog("[osa_snap] ★ PIT: fast PIT 가 아니다 — 상태를 비운 채 저장한다\n");
        return;
    }

    s->ctrl = pit->ctrl;

    for (int i = 0; i < 3; i++) {
        const ctrf_t  *c = &pit->counters[i];
        osa_pit_ctr_t *d = &s->ctr[i];

        uint8_t rw = (uint8_t) ((c->ctrl >> 4) & 3);

        d->mode           = c->m;
        d->access         = rw;
        d->bcd            = c->bcd;
        d->gate           = (uint8_t) (c->gate != 0);
        d->out            = (uint8_t) (c->out != 0);
        d->latched        = (uint8_t) (c->latched != 0);
        d->status_pending = (uint8_t) (c->do_read_status != 0);
        d->latched_status = c->read_status;
        /* lo/hi 모드에서 wm/rm 이 3 → 0 으로 토글하며 «다음은 상위 바이트» 를
         * 나타낸다 (pit_fast.c 의 write/read case 3 → case 0). */
        d->wr_phase       = (uint8_t) ((rw == 3) && (c->wm == 0));
        d->rd_phase       = (uint8_t) ((rw == 3) && (c->rm == 0));
        /* 86Box 는 lo/hi 쓰기의 부분 하위 바이트를 reload(l) 자리에 그대로 담아
         * 둔다 — 우리처럼 따로 두지 않는다.  기록만 해 둔다. */
        d->wr_latch_lo    = (uint8_t) (c->l & 0xff);
        d->running        = (uint8_t) (c->running != 0);
        /* 제어워드는 썼는데 초기 카운트가 아직 안 온 상태 = 86Box `initial`. */
        d->awaiting_count = (uint8_t) (c->initial != 0);
        d->null_count     = 0; /* fast PIT 엔 별도 필드가 없다 */
        d->latched_value  = c->rl;
        d->reload         = c->l;

        int cnt = pit_devs[0].get_count(pit_devs[0].data, i);
        if (cnt < 0)
            cnt = 0;
        if (cnt > 0xffff)
            cnt = 0xffff;
        d->count = (uint16_t) cnt;
    }
}

static int
osa_pit_load(const void *buf, uint32_t size)
{
    if (size != sizeof(osa_pit_t))
        return -1;

    const osa_pit_t *s = (const osa_pit_t *) buf;

    /* ★0x61 을 «값 대입» 이 아니라 «포트 쓰기 재생» 으로 되돌린다.  이 한 번의
     * 쓰기가 ppi.pb · speaker_gated · speaker_enable · 카운터 2 GATE 를 전부
     * 원래 만든 코드로 다시 만든다 (VGA 에서 세운 것과 같은 처방).
     *
     * ★카운터 복원 **앞**에 둔다.  port_6x_write 의 set_gate 가 카운터 2 의
     * 타이머를 건드리는데, 뒤에 두면 방금 정확히 되세운 위상을 흔든다.  게이트의
     * 최종 권위는 아래 ctr[2].gate 복원이고, 여기서 필요한 것은 스피커 쪽
     * 파생물(speaker_gated / speaker_enable / ppi.pb)이다.
     *
     * 이게 없으면 스피커 인에이블이 **로드 직전 게스트가 남긴 값**으로 남는다 —
     * 울리던 타이틀 위에 다른 스냅샷을 얹으면 아무도 끄지 않아 비프가 영영
     * 계속된다 (2026-08-08 사용자 보고: Keen1 플레이 중 Doom2 스냅샷 로드). */
    if (s->port61_valid)
        outb(0x0061, s->port61);
    else
        pclog("[osa_snap] ★ PIT: 페이로드에 0x61 이 없다 — 스피커 상태는 "
              "로드 직전 게스트 것이 남는다\n");

    pitf_t *pit = osa_pit_fast();
    if (!pit) {
        pclog("[osa_snap] ★ PIT: fast PIT 가 아니다 — 로드를 건너뛴다\n");
        return 0;
    }

    pit->ctrl = s->ctrl;

    for (int i = 0; i < 3; i++) {
        const osa_pit_ctr_t *d = &s->ctr[i];
        ctrf_t              *c = &pit->counters[i];

        /* ★카운터 1(DRAM 리프레시)이 통째로 0 인 페이로드는 «멈춰 있다» 가 아니라
         * «그 세이버가 CH1 을 모델링하지 않는다» 는 뜻이다(우리 축도 2026-08-11
         * 이전에는 그랬다).  0 을 믿고 실으면 이 카운터의 OUT 이 서지 않아
         * pit_refresh_timer_at() 이 ppi.pb 비트 4 를 영영 안 뒤집고, 실 BIOS 의
         * 리프레시 대기 지연 루프가 못 빠져나온다 — 실측: 게스트가
         * F000:ED6C(`in al,0x61 / test al,0x10 / jz`)에 못 박히고, 키는 BIOS
         * 버퍼에 쌓이기만 하며, 음악(SB DMA)만 자율로 계속 났다.
         * 구멍을 «상태» 로 받아들이지 않고 살아있는 머신의 CH1 을 그대로 둔다.
         * [[feedback_zero_is_never_a_which_axis_sentinel]] */
        if (i == 1 && d->mode == 0 && d->reload == 0 && d->running == 0 &&
            d->count == 0 && d->access == 0) {
            pclog("[osa_snap] ★ PIT: ctr[1] 이 비어 있다 — CH1 을 모델링하지 않는 "
                  "세이버다.  리프레시 카운터는 이 머신 것을 유지한다\n");
            continue;
        }

        c->m              = d->mode;
        c->ctrl           = (uint8_t) ((c->ctrl & ~0x30u) | ((d->access & 3u) << 4));
        c->bcd            = d->bcd;
        c->gate           = d->gate;
        c->out            = d->out;
        c->latched        = d->latched;
        c->do_read_status = d->status_pending;
        c->read_status    = d->latched_status;
        c->rl             = d->latched_value;
        c->l              = d->reload;
        c->running        = d->running;
        c->initial        = d->awaiting_count;
        c->count          = d->count;

        if (d->access == 3) {
            c->wm = d->wr_phase ? 0 : 3;
            c->rm = d->rd_phase ? 0 : 3;
        } else {
            c->wm = d->access;
            c->rm = d->access ? d->access : 3;
        }

        /* ★타이머 위상 복원.  count 는 곧 «남은 시간 / pit_const» 이므로
         * 역으로 걸어 주면 원래 위상으로 돌아간다 (설계 D4 — 파생 상태는
         * 옮기지 않고 다시 유도한다). */
        /* 엔진이 타이머 목록을 리베이스했으면 이 타이머 위상은 이미 정확하다.
         * 거기다 count 에서 되유도하면 나눗셈 절삭만큼 오히려 어긋난다 —
         * 되유도는 시간축이 남의 것일 때(교차 로드)만 의미가 있다. */
        if (osa_snap_timers_rebased()) {
            /* 위상 그대로 둔다 */
        } else if (c->using_timer && c->running && c->pit_const) {
            uint64_t units = d->count;
            if (c->m == 3)
                units >>= 1; /* mode 3 은 읽을 때 <<1 되어 나온다 */
            if (units == 0)
                units = 1;
            timer_set_delay_u64(&c->timer, units * c->pit_const);
        } else {
            timer_disable(&c->timer);
        }
    }

    /* ★포트 0x61 비트 5(카운터 2 의 OUT)를 되살린다.
     *
     * 그 비트는 `ppi.pb` 가 아니라 전역 `ppispeakon` 에서 나오고(port_6x.c:93),
     * `ppispeakon` 은 **OUT 이 변할 때 부르는 콜백** 안에서만 대입된다
     * (pit.c:862 pit_speaker_timer).  위 루프는 `c->out` 을 직접 써 넣으므로 그
     * 콜백을 거치지 않는다 — 그래서 로드 뒤 86Box 는 «복원된 카운터 OUT» 과
     * «포트 0x61 이 보고하는 OUT» 이 서로 모순인 상태로 돈다.
     *
     * 그리고 그 모순은 스스로 낫지 않는다.  카운터 2 는 보통 GATE 가 내려가
     * 멈춰 있고(모드 3 + GATE=0 → OUT 은 HIGH 로 고정), 멈춘 카운터는 OUT 을
     * 바꾸지 않으므로 콜백이 영영 안 돈다.  드물게 갱신되는 파생 캐시가 가장
     * 오래 거짓말한다.
     *
     * 실측 2026-08-17, win95-predirscan-trio64 로 양축 포트 스트림 대조:
     * 스냅샷의 ctr[2] 는 mode=3 gate=0 out=1 이고 port61=0x0C 인데,
     *     우리 축   in 0061 → 2C/3C  (bit5=1) 124.6만회
     *     86Box     in 0061 → 0C/1C  (bit5=0)  76.1만회
     * 로 전량 갈렸다.  82C54 데이터시트대로 모드 3 에서 GATE 를 내리면 OUT 은
     * 즉시 HIGH 이므로 1 이 옳고, 0 은 이 로더가 남긴 콜드부팅 잔재였다.
     *
     * `speakon` 까지 같이 세우는 것은 콜백이 그 둘을 항상 함께 정하기 때문이다
     * (짧은 카운트는 가청음이 아니라서 오디오 쪽만 끈다).  같은 자리에서 안
     * 세우면 다음에 이 규칙이 바뀔 때 한쪽만 따라간다. */
    {
        int out2 = pit->counters[2].out ? 1 : 0;
        uint16_t cnt = pit_devs[0].get_count(pit_devs[0].data, 2);
        int      l   = cnt ? cnt : 0x10000;

        ppispeakon = out2;
        speakon    = (l < 25) ? 0 : out2;
    }
    return 0;
}

static osa_snap_ops_t osa_pit_ops = {
    .name    = "pit",
    .magic   = 0x20544950u, /* 'PIT ' */
    .version = 3,           /* OS Adapter §pit-snap-8254 와 맞춤 */
    .size    = osa_pit_size,
    .save    = osa_pit_save,
    .load    = osa_pit_load,
};

void
osa_snap_pit_register(void)
{
    osa_snap_register(&osa_pit_ops);
}
