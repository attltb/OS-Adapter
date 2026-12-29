/*
 * osa_snap_pirq — 'PIRQ' 를 **의도적으로 no-op 으로** 받는다
 *
 * 저쪽(OS-Adapter/src/guest/pci/pci_irq.c)은 레벨 트리거 PCI IRQ 의 공유 상태를
 *     UINT32 irq_level[4][16];      // [PIRQ][IRQ] -> 어느 슬롯이 붙들고 있나
 * 로 들고, 이 축에는 그 «슬롯별» 정보가 아예 없다.  86Box 는 같은 사실을 PIC 에서
 * 개수로 센다 — pic.c picint_common():
 *     set ? dev->lines[b]++ : dev->lines[b]--;
 *
 * ★그리고 그 lines[] 는 **PIC 모듈이 이미 싣는다**(osa_snap_devices.c 의 PIC
 *   저장이 `if (d->lines[i]) lvl |= 1<<i` 로 IRQ 별 레벨 비트맵을 넣는다).
 *   그러므로 여기서 다시 옮기면 **같은 사실을 두 모듈이 싣게 되고**, 둘이 어긋나는
 *   날이 오면 어느 쪽이 옳은지 말해 줄 사람이 없다.
 *
 * ★처음에는 pci_irq_hold[] 에 매핑했는데 그건 틀렸다.  이 판의 86Box 에서 그
 *   배열은 **선언·리셋에서 0 으로 지우기 말고는 아무도 쓰지 않는다** — 죽은
 *   상태다.  모듈은 컴파일되고 왕복도 통과했지만 언제나 0 을 옮겼고, 그게
 *   「0 아닌 값이 옮겨지나」를 물었을 때 드러났다.  게이트가 0 만 보고 통과한
 *   것은 표본이 나빠서가 아니라 **옮길 것이 없어서**였다.
 *
 * 그래서 이 모듈은 등록은 하되 아무것도 하지 않고, 무엇을 왜 안 하는지 로그로
 * 말한다.  아예 등록하지 않으면 「미구현 모듈 — 건너뜀」이라는 일반 메시지만 남고,
 * 다음 사람이 같은 오매핑을 다시 할 여지가 남는다.
 */
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include <86box/86box.h>
#include <86box/device.h>
#include <86box/pci.h>
#include <86box/osa_snap.h>

#define OSA_PIRQ_SIZE 256u

static uint32_t
osa_pirq_size(void)
{
    return OSA_PIRQ_SIZE;
}

/* 저장: 이 축에는 슬롯별 정보가 없다.  0 을 싣는 것은 «아무도 안 붙들고 있다» 는
 * 주장이 아니라 «이 축은 이 형식으로 말할 수 없다» 는 뜻이고, 받는 쪽은 PIC
 * 모듈에서 같은 사실을 이미 받는다. */
static void
osa_pirq_save(void *buf)
{
    memset(buf, 0x00, OSA_PIRQ_SIZE);
}

static int
osa_pirq_load(const void *buf, uint32_t size)
{
    const uint32_t *cell = (const uint32_t *) buf;
    uint32_t        any  = 0;

    if (size != OSA_PIRQ_SIZE)
        return -1;

    for (int k = 0; k < 64; k++)
        any |= cell[k];

    if (any)
        pclog("[osa_snap] pirq: 저장 축이 레벨 어서션을 들고 있었다 — 이 축은 그것을 "
              "PIC 모듈(lines[])로 이미 받았다.  슬롯별 정보는 여기 형식이 없어 "
              "버린다\n");
    return 0;
}

static osa_snap_ops_t osa_pirq_ops = {
    .name    = "pci_irq",
    .magic   = 0x51524950u, /* 'PIRQ' */
    .version = 1,
    .size    = osa_pirq_size,
    .save    = osa_pirq_save,
    .load    = osa_pirq_load,
};

void
osa_snap_pirq_register(void)
{
    osa_snap_register(&osa_pirq_ops);
}
