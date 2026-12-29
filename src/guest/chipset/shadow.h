#ifndef GUEST_CHIPSET_SHADOW_H
#define GUEST_CHIPSET_SHADOW_H

#include <efi.h>

/*
 * shadow.h — routing of the legacy ROM window 0xC0000-0xFFFFF (shadow RAM).
 *
 * Chipset-neutral: the board's chipset model (i440fx.c PAM · sis471.c) says
 * which region gets which attribute; this module installs the mapping.
 *
 * Regions (index · range) — the i440FX PAM granularity, the finest any modelled
 * chipset needs:
 *   0        0xF0000-0xFFFFF (64 KB)
 *   1..12    0xC0000-0xEFFFF in 16 KB steps (1 = 0xC0000, 12 = 0xEC000)
 *
 * Attribute (2 bits, the PAM encoding):
 *   bit 0  reads go to DRAM   (else to ROM / the bus)
 *   bit 1  writes go to DRAM  (else dropped)
 */
#define SHADOW_RD_DRAM  0x01
#define SHADOW_WR_DRAM  0x02

/* Capture the ROM backing and install the power-on state (attr 0 everywhere).
 * Once per run, before the chipset model. */
void shadow_init(void);

/* One region by index (above). */
void shadow_set(int idx, UINT8 attr);

/* Every region lying wholly inside [base, base+size). */
void shadow_set_range(UINT32 base, UINT32 size, UINT8 attr);

/* The attribute in force at gpa (0 outside the window). */
UINT8 shadow_attr_at(UINT32 gpa);

/*
 * Re-capture the ROM backing from the current guest_pages[] for every region
 * still at attr 0.  shadow_init captures before bios_init runs, so the F-region
 * backing is the original empty guest RAM, not the BIOS image; a HARD reset
 * that rolls back to attr 0 would then strand the reset vector.  Called right
 * after bios_init (and after a PCI ROM BAR changes the window).
 */
void shadow_recapture_rom_backing(void);

/* Re-assert the decode over a GPA range whose mapping a PCI ROM BAR overlay
 * overwrote and then tore down. */
void shadow_reassert(UINT64 base, UINT64 size);

/* §vapic-ram — keep [base, base+size) (page-rounded) DRAM read-write over any PAM state (size 0 = none).  The
 * kvmvapic option ROM's data area (guest/irq/vapic.c); one range. */
void shadow_force_ram(UINT32 base, UINT32 size);

/* §anomaly-dump — the bytes the guest sees at gpa right now (blkring.c). */
void shadow_copy(UINT32 gpa, UINT8 *dst, UINT32 len);

/* §s3-carry (DESIGN-POWER-MANAGEMENT · 2026-12-07 사용자 A) — S3 깨움은 VMM 을 새로 띄운다 (장치 리셋).  셰도 RAM
 * (SeaBIOS 의 F 세그먼트 복사본 · 그 런타임 변수 · 옵션 ROM) 은 RAM 이라 넘어가야 한다 — 영역마다 속성 · DRAM 내용.
 * load 는 DRAM 내용을 채우고 속성대로 다시 맵한다 (QEMU 처럼 PAM 이 리셋을 넘는다 → 리셋 벡터가 HaveRunPost=1 을 본다). */
int  shadow_s3_save(void *file);   /* FILE * · 0 = ok */
int  shadow_s3_load(void *file);

#endif /* GUEST_CHIPSET_SHADOW_H */
