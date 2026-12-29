/*
 * osa_snap_smm — SMRAM(0xA0000-0xBFFFF)의 «내용» 을 받는다
 *
 * 정본 레이아웃 = OS-Adapter/src/guest/smm.c (smm_snap_v1_t v2).
 * 헤더 264 바이트 + SMRAM 128 KB 페이지 RLE.
 *
 * ★왜 별도 모듈인가 — 0xA0000-0xBFFFF 는 **별칭**이다.  SMM 밖에서는 비디오
 * 카드의 VRAM 이고 SMM 안에서는 메인 DRAM(=SMRAM)이며, BIOS 의 SMI 핸들러는
 * 그 DRAM 의 SMBASE+0x8000 에 산다.  교환 포맷의 메모리 섹션은 «게스트가 보는
 * 주소공간» 이라 그 구간에 VGA 바이트를 싣는다 — 핸들러는 파일에 아예 안 들어간다.
 * 86Box 에서 그 구간의 실체는 `ram[0xA0000..]` 이고(smram.c: ram_base >= 0xA0000
 * 이면 `ram + ram_base` 가 SMRAM 백킹), VRAM 은 svga->vram 으로 따로 있다.
 * 즉 메모리 섹션을 그대로 적용하면 86Box 의 SMRAM 이 남의 VGA 바이트로 덮이고,
 * 재개 후 첫 SMI 가 쓰레기를 실행한다.
 *
 * ★그래서 두 가지가 짝이어야 한다:
 *   ① 이 모듈이 SMRAM 내용을 ram + 0xA0000 에 되살린다
 *   ② 보내는 쪽이 그 범위를 §owned-ranges 로 선언한다 (smm.c) — 안 그러면
 *      TLV 뒤에 오는 메모리 섹션이 방금 되살린 것을 도로 지운다
 *
 * SMRAMC(D_OPEN/D_LCK 등 라우팅)는 여기서 안 건드린다.  86Box 에서는 pci 모듈이
 * 컨피그 쓰기를 되돌리면서 i4x0_write 의 SMRAM 경로가 다시 서기 때문이다 —
 * 44FX 모듈이 PAM 을 다루는 방식과 같은 이유로, 여기서 또 만지면 원장이 둘이 된다.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include <86box/86box.h>
#include <86box/device.h>
#include <86box/mem.h>
#include <86box/plat.h>
#include "cpu.h"
#include <86box/osa_snap.h>

#define OSA_SMRAM_BASE  0x000a0000u
#define OSA_SMRAM_SIZE  0x00020000u          /* 128 KB */
#define OSA_SMRAM_PAGES (OSA_SMRAM_SIZE / 4096u)

/* 정본 smm_snap_v1_t — packed, 4 + 4 + 32*8 = 264 B.
 * ★필드에 w_ 접두사를 붙인다: `in_smm`/`smbase` 는 86Box 에서 cpu_state 를 가리키는
 * **매크로**(cpu.h)라, 같은 이름을 구조체 멤버로 쓰면 선언 자체가 깨진다. */
typedef struct __attribute__((packed)) {
    uint8_t  w_in_smm;
    uint8_t  w_overlay_active;
    uint8_t  w_cached_smram_reg;
    uint8_t  w_reserved;
    uint32_t w_smbase;
    uint64_t w_saved_hpa[OSA_SMRAM_PAGES]; /* OS Adapter 의 HVA 캐시 — 우리에겐 무의미 */
} osa_smm_meta_t;

static uint32_t
osa_smm_size(void)
{
    return (uint32_t) sizeof(osa_smm_meta_t) + OSA_SMRAM_SIZE;  /* RLE 전 상한 */
}

static int
osa_smm_save_stream(FILE *f)
{
    osa_smm_meta_t meta;

    memset(&meta, 0, sizeof(meta));
    meta.w_in_smm = in_smm ? 1 : 0;
    meta.w_smbase = smbase;
    /* overlay_active / saved_hpa 는 OS Adapter 의 EPT 오버레이 구현 상태다.
     * 86Box 엔 대응물이 없고(별칭을 mem_mapping 으로 라우팅한다) 0 이 «오버레이
     * 안 걸림» 이라 그대로 0 을 보낸다.  cached_smram_reg 도 같은 이유로 0 —
     * 라우팅은 pci 모듈이 되살린다. */

    if (fwrite(&meta, 1, sizeof(meta), f) != sizeof(meta))
        return -1;

    if (ram == NULL)
        return -1;

    return osa_snap_write_pages_rle(f, ram + OSA_SMRAM_BASE, OSA_SMRAM_SIZE);
}

static int
osa_smm_load_stream(FILE *f, uint32_t size)
{
    osa_smm_meta_t meta;

    (void) size;   /* RLE 후 크기는 가변 — TLV.size 만 신뢰 (44FX 와 동일) */

    if (fread(&meta, 1, sizeof(meta), f) != sizeof(meta))
        return -1;

    if (ram == NULL || mem_size < 1024)
        return -1;

    smbase = meta.w_smbase;

    /* ★in_smm 은 «값» 이 아니라 «모드» 다 — 세우려면 smram_backup_all() +
     * smram_recalc_all(0) 로 매핑까지 같이 옮겨야 하고, 그건 SMI 진입 경로의
     * 일이지 로더의 일이 아니다.  스냅샷은 세이프포인트에서 뜨므로 정상적으로
     * 0 이고, 아니면 재개 자체가 성립하지 않으니 남기고 넘어간다. */
    if (meta.w_in_smm)
        pclog("[osa_snap] ★ SMM: 스냅샷이 in_smm=1 이다 — 86Box 는 SMM 밖에서만 "
              "재개할 수 있어 모드는 옮기지 않는다\n");

    if (osa_snap_read_pages_rle(f, ram + OSA_SMRAM_BASE, OSA_SMRAM_SIZE) != 0)
        return -1;

    /* ★그리고 메모리 섹션이 이것을 도로 덮지 못하게 한다.  보내는 쪽도 선언하지만
     * (OS Adapter smm.c) 그 선언이 없던 시절의 스냅샷은 그것만으로는 못 살린다. */
    osa_snap_declare_owned(OSA_SMRAM_BASE, OSA_SMRAM_SIZE);

    pclog("[osa_snap] SMM: SMRAM 128 KB 복원, smbase=%08X\n", smbase);
    return 0;
}

static osa_snap_ops_t osa_smm_ops = {
    .name        = "smm",
    .magic       = 0x204d4d53u, /* 'SMM ' */
    .version     = 2,           /* OS Adapter smm_snap_ops v2 와 맞춤 */
    .size        = osa_smm_size,
    .save_stream = osa_smm_save_stream,
    .load_stream = osa_smm_load_stream,
};

void
osa_snap_smm_register(void)
{
    osa_snap_register(&osa_smm_ops);
}
