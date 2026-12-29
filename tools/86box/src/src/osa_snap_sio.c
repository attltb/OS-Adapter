/*
 * osa_snap_sio — Winbond W83877F 슈퍼 I/O 를 «OS Adapter 페이로드» 로
 *
 * 정본 레이아웃 = OS-Adapter/src/guest/port/superio.c 의 sio_snap_save().
 * 272 B, 바이트 오프셋 그대로:
 *
 *   [0..255]  regs[256]           설정 레지스터 파일
 *   [256]     present             이 보드에 칩이 있나
 *   [257]     unlocked            설정 창이 열려 있나  (86Box 는 `locked` — 반대다)
 *   [258]     tries               연속으로 본 키 바이트 수
 *   [259]     cur_reg             현재 선택된 레지스터
 *   [260]     key                 창을 여는 바이트
 *   [261]     key_times           그 바이트를 몇 번 연속 써야 하나
 *   [262]     rw_locked           CR09 비트 6: 0x18 미만이 0xFF 로 읽히나
 *   [263..264] base (LE16)        설정 창 베이스 (0x3F0 / 0x250)
 *   [265..271] 0                  패딩
 *
 * ★`unlocked` 는 86Box 의 `locked` 를 뒤집은 것이다.  저쪽 주석이 왜 이름을
 *   바꿨는지 적어 두었다 — 「거기서는 «설정 창이 열려 있다» 를 뜻하는데 매번
 *   거꾸로 읽힌다」.  옮길 때 뒤집는 것을 잊으면 로드 직후 설정 창이 반대 상태가
 *   되고, 게스트의 다음 키 시퀀스가 통째로 어긋난다.
 *
 * ★`present` 는 저쪽에서 fingerprint 이기도 하다(칩 없는 보드에 실으면 거절).
 *   이 축에서는 인스턴스 유무가 곧 그 답이다.
 *
 * ★irq_map/dma_map 은 옮기지 않는다 — 보드가 정하는 배선이지 런 상태가 아니다.
 *   fdc/uart/lpt 포인터도 마찬가지로 호스트 쪽이다.
 */
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include <86box/86box.h>
#include <86box/device.h>
#include <86box/osa_snap.h>

/* sio_w83877.c 의 w83877_init 이 채운다.  그 칩이 없는 머신이면 NULL.
 * 구조체 정의가 그 .c 안에만 있으므로 void* 로 받고 여기서 오프셋을 쓰지 않는다 —
 * 대신 필요한 필드만 접근자로 뚫는다. */
void *osa_sio_dev = NULL;

/* sio_w83877.c 안의 w83877_t 레이아웃 (그 파일 상단):
 *   uint8_t tries, has_ide, dma_map[4], irq_map[10], regs[256];
 *   uint16_t reg_init; int locked, rw_locked, cur_reg, base_address, key, key_times;
 * 구조체를 여기서 다시 선언하면 «기계의 사실을 옆에 베낀 것» 이 되어 조용히 썩는다.
 * 그래서 그 파일이 접근자를 내준다. */
extern uint8_t *osa_sio_regs(void *dev);
extern int      osa_sio_get(void *dev, int which);
extern void     osa_sio_set(void *dev, int which, int v);

/* osa_sio_get/set 의 `which` */
enum { OSA_SIO_TRIES = 0, OSA_SIO_LOCKED, OSA_SIO_RW_LOCKED,
       OSA_SIO_CUR_REG, OSA_SIO_KEY, OSA_SIO_KEY_TIMES, OSA_SIO_BASE };

#define OSA_SIO_SIZE 272u

static uint32_t
osa_sio_size(void)
{
    return OSA_SIO_SIZE;
}

static void
osa_sio_save(void *buf)
{
    uint8_t *b = (uint8_t *) buf;

    memset(b, 0x00, OSA_SIO_SIZE);

    if (osa_sio_dev == NULL) {
        pclog("[osa_snap] sio: 이 머신에 W83877 이 없다 — present=0 으로 싣는다\n");
        return;                                  /* present(=b[256]) 는 0 */
    }

    memcpy(b, osa_sio_regs(osa_sio_dev), 256);
    b[256] = 1;                                                     /* present  */
    b[257] = osa_sio_get(osa_sio_dev, OSA_SIO_LOCKED) ? 0 : 1;      /* unlocked */
    b[258] = (uint8_t) osa_sio_get(osa_sio_dev, OSA_SIO_TRIES);
    b[259] = (uint8_t) osa_sio_get(osa_sio_dev, OSA_SIO_CUR_REG);
    b[260] = (uint8_t) osa_sio_get(osa_sio_dev, OSA_SIO_KEY);
    b[261] = (uint8_t) osa_sio_get(osa_sio_dev, OSA_SIO_KEY_TIMES);
    b[262] = osa_sio_get(osa_sio_dev, OSA_SIO_RW_LOCKED) ? 1 : 0;
    b[263] = (uint8_t) (osa_sio_get(osa_sio_dev, OSA_SIO_BASE) & 0xff);
    b[264] = (uint8_t) ((osa_sio_get(osa_sio_dev, OSA_SIO_BASE) >> 8) & 0xff);
}

static int
osa_sio_load(const void *buf, uint32_t size)
{
    const uint8_t *b = (const uint8_t *) buf;

    if (size != OSA_SIO_SIZE)
        return -1;

    if (osa_sio_dev == NULL) {
        if (b[256])
            pclog("[osa_snap] ★ sio: 저장 축엔 W83877 이 있었는데 이 머신엔 없다 "
                  "— 272 B 를 버린다\n");
        return 0;
    }

    if (!b[256]) {
        pclog("[osa_snap] ★ sio: 저장 축엔 W83877 이 없었다 — 이 칩의 상태는 "
              "그대로 둔다(없는 것을 지어내지 않는다)\n");
        return 0;
    }

    memcpy(osa_sio_regs(osa_sio_dev), b, 256);
    osa_sio_set(osa_sio_dev, OSA_SIO_LOCKED,    b[257] ? 0 : 1);   /* 뒤집는다 */
    osa_sio_set(osa_sio_dev, OSA_SIO_TRIES,     b[258]);
    osa_sio_set(osa_sio_dev, OSA_SIO_CUR_REG,   b[259]);
    osa_sio_set(osa_sio_dev, OSA_SIO_KEY,       b[260]);
    osa_sio_set(osa_sio_dev, OSA_SIO_KEY_TIMES, b[261]);
    osa_sio_set(osa_sio_dev, OSA_SIO_RW_LOCKED, b[262] ? 1 : 0);
    osa_sio_set(osa_sio_dev, OSA_SIO_BASE,      b[263] | (b[264] << 8));

    pclog("[osa_snap] sio load: base=%04X unlocked=%d key=%02X x%d cur_reg=%02X "
          "rw_locked=%d CR09=%02X CR23=%02X\n",
          b[263] | (b[264] << 8), b[257], b[260], b[261], b[259], b[262],
          b[0x09], b[0x23]);
    return 0;
}

static osa_snap_ops_t osa_sio_ops = {
    .name    = "sio",
    .magic   = 0x204F4953u, /* 'SIO ' */
    .version = 1,
    .size    = osa_sio_size,
    .save    = osa_sio_save,
    .load    = osa_sio_load,
};

void
osa_snap_sio_register(void)
{
    osa_snap_register(&osa_sio_ops);
}
