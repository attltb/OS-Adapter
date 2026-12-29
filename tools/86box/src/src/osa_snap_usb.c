/*
 * osa_snap_usb — PIIX3 USB(UHCI) 레지스터 파일을 «OS Adapter 페이로드» 로
 *
 * 정본 레이아웃 = OS-Adapter/src/guest/pci/piix3_usb.c 의 스냅샷 모듈.
 * 32 바이트, UHCI I/O 공간 그대로다:
 *
 *   00 USBCMD(w)  02 USBSTS(w)  04 USBINTR(w)  06 FRNUM(w)
 *   08 FRBASEADD(l)  0C SOFMOD(b)  10 PORTSC1(w)  12 PORTSC2(w)   (14-1F 예약)
 *
 * ne2k 모듈과 달리 필드를 하나씩 옮길 이유가 없다 — 양축이 같은 «I/O 오프셋 배열»
 * 로 들고 있고 크기도 32 로 같다(86box/usb.h: `uint8_t uhci_io[32]`,
 * 저쪽: `static UINT8 uhci[32]`).  구조체가 아니라 레지스터 파일이라서 그렇다.
 *
 * ★BAR 베이스·I/O 디코드 여부는 여기 없다.  그것은 PCI config 이고 두 축 모두
 *   자기 방식으로 복원한다(저쪽은 pci 모듈, 이쪽은 intel_piix 의 regs[2]).
 *   같은 사실을 두 모듈이 실으면 언젠가 둘이 어긋난다.
 *
 * ★uhci_io_base / uhci_enable 도 옮기지 않는다 — 파생값이다.  86Box 는 그 둘로
 *   io_sethandler 를 걸어 두는데, 그것은 «호스트 쪽 배선» 이라 페이로드에 실을
 *   것이 아니라 config 복원 뒤 재유도되어야 한다
 *   (uhci_update_io_mapping 을 부르는 것은 intel_piix 의 몫).
 */
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include <86box/86box.h>
#include <86box/device.h>
#include <86box/timer.h>
#include <86box/mem.h>
#include <86box/usb.h>
#include <86box/osa_snap.h>

/* usb.c 의 usb_init 이 채운다.  USB 없는 머신이면 NULL. */
usb_t *osa_usb_dev = NULL;

#define OSA_USB_SIZE 32u

static uint32_t
osa_usb_size(void)
{
    return OSA_USB_SIZE;
}

static void
osa_usb_save(void *buf)
{
    uint8_t *p = (uint8_t *) buf;

    if (osa_usb_dev == NULL) {
        /* 장치가 없으면 «전원투입 상태» 를 싣는다.  0 으로 채우면 SOFMOD 와
         * PORTSC 의 하드와이어 비트가 0 이 되어, 받는 쪽이 «레지스터가 없는 칩»
         * 으로 읽는다 — 없는 것과 꺼진 것은 다르다. */
        memset(p, 0x00, OSA_USB_SIZE);
        p[0x0c] = 0x40;
        p[0x10] = p[0x12] = 0x80;
        pclog("[osa_snap] usb: 장치 없음 — 전원투입 값으로 채운다\n");
        return;
    }

    memcpy(p, osa_usb_dev->uhci_io, OSA_USB_SIZE);
}

static int
osa_usb_load(const void *buf, uint32_t size)
{
    const uint8_t *p = (const uint8_t *) buf;

    if (size != OSA_USB_SIZE)
        return -1;

    if (osa_usb_dev == NULL) {
        pclog("[osa_snap] ★ usb: 이 머신에 USB 컨트롤러가 없다 — 32 B 를 버린다\n");
        return 0;
    }

    memcpy(osa_usb_dev->uhci_io, p, OSA_USB_SIZE);

    pclog("[osa_snap] usb load: CMD=%04X STS=%04X INTR=%02X FRNUM=%04X "
          "SOFMOD=%02X PORTSC=%04X/%04X\n",
          p[0x00] | (p[0x01] << 8), p[0x02] | (p[0x03] << 8), p[0x04],
          p[0x06] | (p[0x07] << 8), p[0x0c],
          p[0x10] | (p[0x11] << 8), p[0x12] | (p[0x13] << 8));
    return 0;
}

static osa_snap_ops_t osa_usb_ops = {
    .name    = "usb",
    .magic   = 0x20425355u, /* 'USB ' */
    .version = 1,
    .size    = osa_usb_size,
    .save    = osa_usb_save,
    .load    = osa_usb_load,
};

void
osa_snap_usb_register(void)
{
    osa_snap_register(&osa_usb_ops);
}
