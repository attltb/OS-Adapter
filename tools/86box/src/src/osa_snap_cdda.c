/*
 * osa_snap_cdda — CD-DA 재생 상태를 «OS Adapter 페이로드 레이아웃» 으로
 *
 * 정본 레이아웃 = OS-Adapter/src/guest/sound/cdda.c §cdda-snap (16 바이트).
 *
 * ★2026-08-08 사용자 보고, 양축 동일 증상.  «공명전(CD-DA 재생중) ↔ Keen1»
 * 로 스냅샷을 오가면 로드 뒤에도 CD 음악이 계속 나온다.  원인은 양축 모두
 * 같다 — 재생 상태를 담는 자리가 **어디에도 없었다**.  우리 쪽은 cdda.c 가
 * 스냅샷에 등록조차 안 돼 있었고, 86Box 는 cdrom_t 를 싣는 모듈이 없었다.
 * 그래서 로드가 «시작» 은 물론 «정지» 도 시킬 수단이 없었고, 들어온 게스트는
 * CD 를 안 건드리니 아무도 그 트랙을 끄지 않는다.
 *
 * 담는 것은 ATAPI 가 보고하는 재생 원장뿐이다.  86Box 의 cd_status 는 우리
 * playing/paused/completed 세 비트를 한 바이트에 접어 둔 것이라 여기서 편다:
 *   CD_STATUS_PLAYING            → playing=1
 *   CD_STATUS_PAUSED             → playing=1 paused=1  (일시정지도 «무장» 이다)
 *   CD_STATUS_PLAYING_COMPLETED  → completed=1
 * ★start_lba 는 86Box 에 대응물이 없다(seek_pos 와 cd_end 만 든다).  0 을 채워
 * «시작이 0» 이라고 거짓말하지 않고 현재 위치를 넣는다 — 재개에 쓰이는 것은
 * cur_lba 이고, start 는 우리 쪽 장부용이다.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include <86box/86box.h>
#include <86box/device.h>
#include <86box/cdrom.h>
#include <86box/osa_snap.h>

#pragma pack(push, 1)
typedef struct {
    uint8_t  playing;
    uint8_t  paused;
    uint8_t  completed;
    uint8_t  reserved;
    uint32_t start_lba;
    uint32_t end_lba;      /* exclusive */
    uint32_t cur_lba;
} osa_cdda_t;
#pragma pack(pop)

_Static_assert(sizeof(osa_cdda_t) == 16, "CDDA payload must be 16 bytes");

/* 우리 구성에서 CD 는 하나다(secondary master).  cdda 는 설계상 단일 스트림이라
 * 첫 번째 드라이브만 본다 — 당대 타이틀은 CD-DA 를 BGM 한 채널로만 썼다. */
static cdrom_t *
osa_cdda_dev(void)
{
    for (int i = 0; i < CDROM_NUM; i++)
        if (cdrom[i].image_path[0] ||
            (cdrom[i].cd_status & CD_STATUS_MASK) != CD_STATUS_EMPTY)
            return &cdrom[i];
    return &cdrom[0];
}

static uint32_t
osa_cdda_size(void)
{
    return (uint32_t) sizeof(osa_cdda_t);
}

static void
osa_cdda_save(void *buf)
{
    osa_cdda_t *s = (osa_cdda_t *) buf;
    memset(s, 0, sizeof(*s));

    const cdrom_t *dev = osa_cdda_dev();
    if (!dev)
        return;

    const uint8_t st = dev->cd_status & CD_STATUS_MASK;
    s->playing   = (st == CD_STATUS_PLAYING) || (st == CD_STATUS_PAUSED);
    s->paused    = (st == CD_STATUS_PAUSED);
    s->completed = (st == CD_STATUS_PLAYING_COMPLETED);
    /* ★86Box 의 seek_pos 는 «MSF 기준 -150» 이 그대로 들어가 있을 수 있다(드라이브를
     * 한 번도 안 쓴 상태에서 0xFFFFFF6A = -150 을 실측).  교환 포맷의 LBA 자리에
     * 음수가 랩어라운드한 값을 담으면 상대가 그걸 «42억 섹터» 로 읽는다 — 그건
     * 하드웨어가 가질 수 없는 값이라 0 으로 접는다. */
    s->cur_lba   = (dev->seek_pos >= 0xFFFF0000u) ? 0u : dev->seek_pos;
    s->end_lba   = dev->cd_end;
    s->start_lba = s->cur_lba;   /* 86Box 에 원래 시작점이 없다 — 위 주석 */
}

static int
osa_cdda_load(const void *buf, uint32_t size)
{
    if (size != sizeof(osa_cdda_t))
        return -1;

    const osa_cdda_t *s = (const osa_cdda_t *) buf;
    cdrom_t *dev = osa_cdda_dev();
    if (!dev)
        return 0;

    const uint8_t was = dev->cd_status & CD_STATUS_MASK;
    const int was_playing = (was == CD_STATUS_PLAYING) || (was == CD_STATUS_PAUSED);

    /* ★교체될 머신이 틀어 두고 있던 것을 먼저 끈다.  이 한 줄이 수정의 본체다 —
     * 나머지는 들어온 상태를 되돌려 놓을 뿐이다. */
    cdrom_stop(dev);
    const uint8_t after_stop = dev->cd_status & CD_STATUS_MASK;

    if (s->playing && (s->end_lba > s->cur_lba)) {
        /* 저장된 «현재 위치» 부터 재개한다 — 이미 지나간 구간을 다시 틀지 않는다.
         * 길이 인자이므로 남은 섹터 수를 준다(ismsf=0 = LBA). */
        cdrom_audio_play(dev, s->cur_lba, s->end_lba - s->cur_lba, 0);
        if (s->paused)
            cdrom_audio_pause_resume(dev, 0x00);   /* 0 = pause */
    } else if (s->completed) {
        /* READ SUB-CHANNEL 이 0x13 을 계속 보고해야 MCI CDAudio 가 «트랙이
         * 끝났다» 를 알고 다음 곡으로 넘어간다.  정지와 구별되는 상태다. */
        dev->cd_status = CD_STATUS_PLAYING_COMPLETED;
    }

    if (was_playing || s->playing)
        pclog("[osa_snap] cdda: playing %d -> %d (lba %u..%u) "
              "cd_status was=%02x after_stop=%02x now=%02x\n",
              was_playing, (int) s->playing, s->cur_lba, s->end_lba,
              was, after_stop, dev->cd_status & CD_STATUS_MASK);
    return 0;
}

static osa_snap_ops_t osa_cdda_ops = {
    .name    = "cdda",
    .magic   = 0x41444443u, /* 'CDDA' */
    .version = 1,           /* OS Adapter §cdda-snap 과 맞춤 */
    .size    = osa_cdda_size,
    .save    = osa_cdda_save,
    .load    = osa_cdda_load,
};

void
osa_snap_cdda_register(void)
{
    osa_snap_register(&osa_cdda_ops);
}
