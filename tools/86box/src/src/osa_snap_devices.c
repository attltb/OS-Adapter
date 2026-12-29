/*
 * osa_snap_devices — 86Box 장치 상태를 «OS Adapter 페이로드 레이아웃» 으로
 *
 * 교환 스키마는 우리 포맷이다 (DESIGN-86BOX-SNAPSHOT.md D1).  즉 각 모듈은
 * OS-Adapter/src/guest/ 아래 그 장치가 쓰는 바이트 배열을 그대로 만들어 낸다.
 * 86Box 가 들고 있는데 그 배열에 자리가 없는 필드가 나오면, 그건 포맷 차이가
 * 아니라 우리 장치 구현의 갭이다 — 우리 쪽을 넓히고 여기서 채운다.
 *
 * 여기 모아두는 이유: 86Box 원본 파일을 최소한만 건드려야 upstream rebase 가
 * 산다.  상태가 헤더로 공개된 장치(pic/pic2 등)는 이 파일만으로 끝나고,
 * 파일-static 인 장치만 해당 .c 에 작은 접근자를 하나 추가한다.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include <86box/86box.h>
#include <86box/device.h>
#include <86box/pic.h>
#include <86box/osa_snap.h>

extern void osa_snap_pit_register(void);
extern void osa_snap_vga_register(void);
extern void osa_snap_i8042_register(void);
extern void osa_snap_cmos_register(void);
extern void osa_snap_dma_register(void);
extern void osa_snap_fdc_register(void);
extern void osa_snap_ata_register(void);
extern void osa_snap_sb16_register(void);
extern void osa_snap_mpu401_register(void);
extern void osa_snap_midiw_register(void);
extern void osa_snap_com_register(void);
extern void osa_snap_lpt_register(void);
extern void osa_snap_pci_register(void);
extern void osa_snap_i440fx_register(void);
extern void osa_snap_piix3_register(void);
extern void osa_snap_smm_register(void);
extern void osa_snap_opl3_register(void);
extern void osa_snap_ne2k_register(void);
extern void osa_snap_usb_register(void);
extern void osa_snap_pirq_register(void);
extern void osa_snap_sio_register(void);
extern void osa_snap_cdda_register(void);

/* ================================================================== */
/* PIC — 8259A ×2                                                      */
/*                                                                     */
/* 정본 레이아웃 = OS-Adapter/src/guest/pic/pic.c §pic-snap-wide.       */
/* 칩당 14 바이트, master 다음 slave:                                   */
/*   0 imr  1 isr  2 irr  3 vector_base  4 icw_step  5 need_icw4        */
/*   6 read_isr  7 elcr  8 line_level  9 lowest_priority                */
/*  10 special_mask  11 auto_eoi  12 rotate_on_autoeoi  13 icw3         */
/* ================================================================== */

#define OSA_PIC_CHIP 14u
#define OSA_PIC_SIZE (OSA_PIC_CHIP * 2u)

static uint32_t
osa_pic_size(void)
{
    return OSA_PIC_SIZE;
}

static void
osa_pic_save_chip(const pic_t *d, uint8_t *p)
{
    uint8_t lvl = 0;
    for (int i = 0; i < 8; i++) {
        if (d->lines[i])
            lvl |= (uint8_t) (1u << i);
    }

    p[0] = d->imr;
    p[1] = d->isr;
    p[2] = d->irr;
    /* ICW2 의 하위 3비트는 8259 가 벡터를 만들 때 IRQ 번호로 덮으므로
     * 우리 쪽 vector_base 와 같은 의미가 되려면 마스킹해야 한다. */
    p[3] = (uint8_t) (d->icw2 & 0xf8);
    /* ★인코딩이 그대로 같다: 86Box STATE_NONE/ICW2/ICW3/ICW4 = 0/1/2/3,
     * 우리 icw_step 도 «다음에 올 ICW» 를 같은 번호로 센다. */
    p[4] = d->state;
    p[5] = (uint8_t) (d->icw1 & 0x01);
    p[6] = (uint8_t) (d->ocw3 & 0x01); /* OCW3 RIS — 다음 읽기가 ISR */
    p[7] = d->elcr;
    p[8] = lvl;
    /* 회전 우선순위: 86Box 는 «지금 최고 우선순위인 IRQ» 를, 우리는 «지금 최저» 를
     * 든다.  같은 상태의 다른 표현이라 ±1 로 오간다. */
    p[9]  = (uint8_t) ((d->priority + 7u) & 7u);
    p[10] = d->special_mask_mode ? 1 : 0;
    p[11] = (d->icw4 & 0x02) ? 1 : 0; /* ICW4 bit1 = AEOI */
    p[12] = d->auto_eoi_rotate ? 1 : 0;
    p[13] = d->icw3;
}

static void
osa_pic_load_chip(pic_t *d, const uint8_t *p)
{
    d->imr  = p[0];
    d->isr  = p[1];
    d->irr  = p[2];
    d->icw2 = p[3];
    d->state = p[4];
    d->icw1 = (uint8_t) ((d->icw1 & ~0x01u) | (p[5] ? 0x01u : 0x00u));
    d->ocw3 = (uint8_t) ((d->ocw3 & ~0x01u) | (p[6] ? 0x01u : 0x00u));
    d->elcr = p[7];
    /* ★근사가 하나 있다: 86Box 는 라인마다 «몇 개가 걸고 있는지» 를 세고
     * (level-triggered 공유), 우리 페이로드는 걸렸다/아니다 한 비트다.
     * 되돌릴 때 1 로 놓으므로, 한 라인을 둘 이상이 잡고 있던 상태는 하나만
     * 잡은 것으로 접힌다.  둘 중 하나가 내려놓으면 그 시점에 라인이 풀린다.
     * 이게 실제로 문제를 만드는지는 재생 게이트가 말해줄 것이다. */
    for (int i = 0; i < 8; i++)
        d->lines[i] = (p[8] & (1u << i)) ? 1u : 0u;
    d->priority          = (uint8_t) ((p[9] + 1u) & 7u);
    d->special_mask_mode = p[10];
    d->icw4              = (uint8_t) ((d->icw4 & ~0x02u) | (p[11] ? 0x02u : 0x00u));
    d->auto_eoi_rotate   = p[12];
    d->icw3              = p[13];
}

static void
osa_pic_save(void *buf)
{
    uint8_t *p = (uint8_t *) buf;
    osa_pic_save_chip(&pic, p);
    osa_pic_save_chip(&pic2, p + OSA_PIC_CHIP);
}

static int
osa_pic_load(const void *buf, uint32_t size)
{
    if (size != OSA_PIC_SIZE)
        return -1;
    const uint8_t *p = (const uint8_t *) buf;
    osa_pic_load_chip(&pic, p);
    osa_pic_load_chip(&pic2, p + OSA_PIC_CHIP);
    /* int_pending / interrupt / 캐스케이드 IRR 비트는 전부 파생이다 —
     * 옮기지 않고 다시 유도한다 (설계 D4). */
    pic_osa_update_pending();
    return 0;
}

static osa_snap_ops_t osa_pic_ops = {
    .name    = "pic",
    .magic   = 0x20434950u, /* 'PIC ' */
    .version = 2,           /* OS Adapter §pic-snap-wide 와 맞춤 */
    .size    = osa_pic_size,
    .save    = osa_pic_save,
    .load    = osa_pic_load,
};

/* ================================================================== */

void
osa_snap_devices_register(void)
{
    osa_snap_register(&osa_pic_ops);
    osa_snap_pit_register();
    osa_snap_vga_register();
    osa_snap_i8042_register();
    osa_snap_cmos_register();
    osa_snap_dma_register();
    osa_snap_fdc_register();
    osa_snap_ata_register();
    osa_snap_sb16_register();
    osa_snap_mpu401_register();
    /* MIDI 와이어 채널 상태 — MPU «칩» 뒤에 온다.  복원이 실제 바이트를
     * 와이어로 내보내므로 MPU 가 먼저 제자리에 있어야 한다. */
    osa_snap_midiw_register();
    /* 직렬·병렬 — 장치는 양축에 다 있었고 여기 모듈만 없었다.  super I/O 가
     * 옮겨 놓은 주소를 이들이 되돌리므로 SIO 보다 뒤에 올 이유가 없다. */
    osa_snap_com_register();
    osa_snap_lpt_register();
    /* ★칩셋은 순서가 있다: pci 가 컨피그 공간을 write 콜백으로 되돌리면서
     * PAM/BAR 라우팅을 재유도하므로, 섀도 RAM 을 싣는 i440fx 보다 **먼저**
     * 와야 한다 (등록 순서 = TLV 파일 순서 = 로드 순서). */
    osa_snap_pci_register();
    osa_snap_i440fx_register();
    osa_snap_piix3_register();
    /* SMRAM 내용.  라우팅(SMRAMC)은 pci 모듈이 이미 되돌렸고 이 모듈은 바이트만
     * 싣는다 — 그래서 칩셋 뒤 아무 데나 와도 된다.  ★대신 보내는 쪽이 그 범위를
     * §owned-ranges 로 선언해야 메모리 섹션이 이것을 덮지 않는다. */
    osa_snap_smm_register();
    osa_snap_opl3_register();
    osa_snap_ne2k_register();
    /* Voodoo 애드온 — 붙은 판에서만 등록된다 (osa_snap_voodoo.c) */
    { extern void osa_snap_voodoo_register(void); osa_snap_voodoo_register(); }
    osa_snap_usb_register();
    osa_snap_pirq_register();
    osa_snap_sio_register();
    osa_snap_cdda_register();
}
