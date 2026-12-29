/*
 * tools/tests/stoswrap.c
 *
 * Diagnostic for 16-bit REP STOSW DI wrap behavior under mmio trap.
 *
 * Hardware spec: 16-bit STOSW uses DI (16-bit), step ±2 with 16-bit
 * arithmetic.  DI 0xFFFE + 2 → 0x10000 → wraps to 0x0000 (lower 16
 * bits keep, ES_base unchanged).  Same 64KB segment, restart at base.
 *
 * Test scenario: Mode 12h planar (so mmio trap on the A000:0 window)
 * + DI=0x8000, CX=0x8000, fill=0xAAAA.  Normal hardware does 32K
 * iters covering full segment (DI 0x8000 → 0xFFFE = 16K iters, then
 * wrap, DI 0x0000 → 0x7FFE = 16K iters, total 32K = full 64KB cover).
 *
 * Our mmio do_string_loop accumulates DI as UINT32 and breaks on
 * region boundary (0xB0000) — the question is whether the broken
 * iteration is correctly resumed in a follow-up trap (the
 * write_index_reg mask might implicitly wrap DI for us) or whether
 * RIP-hold loops forever / iters are lost.
 *
 * Verdict per byte:
 *   - off_0000..off_7FFE were filled by the *wrapped* portion of the
 *     REP — these are the iters our loop would have to give to
 *     follow-up traps.
 *   - off_8000..off_FFFE were filled by the *pre-wrap* portion — easy
 *     case, single trap handles them.
 *
 * If all sample offsets read 0xAA, the wrap is correctly handled
 * end-to-end.  If only off_8000+ are 0xAA and off_0000+ stay 0x00
 * (mode 12 initial clear), we're losing the wrapped iters.  If the
 * test never returns, we're hanging like the pre-fix S39 path.
 */

#include <i86.h>
#include "test_lib.h"

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = \
    "mov ah, 00h"             \
    "int 10h"                 \
    parm [al]                 \
    modify [ax];

extern void vga_idx_write(unsigned int idx_port, unsigned char idx,
                          unsigned char data);
#pragma aux vga_idx_write =       \
    "out dx, al"                   \
    "inc dx"                       \
    "mov al, ah"                   \
    "out dx, al"                   \
    parm [dx] [al] [ah]            \
    modify [ax dx];

/* REP STOSW with explicit ES / DI / CX / AX setup.
 * Tiny model preserves DS but we change ES, so push/pop. */
extern void rep_stosw_far(unsigned int es_seg, unsigned int di_start,
                          unsigned int cx_count, unsigned int ax_fill);
#pragma aux rep_stosw_far =      \
    "push es"                     \
    "mov es, bx"                  \
    "rep stosw"                   \
    "pop es"                      \
    parm [bx] [di] [cx] [ax]      \
    modify [ax bx cx di];

#define TAG "[STOSWRAP] "

int main(void)
{
    unsigned char __far *vram;

    log_str(TAG); log_str("begin\n");

    /* Enter Mode 12h planar — this turns on the A0000-AFFFF mmio
     * trap (need_trap = graphics_alpha=1 && chain_four=0 && mm!=3). */
    log_str(TAG); log_str("set-mode-12\n");
    int10_set_mode(0x12);

    /* Axis-symmetric GC/Seq reset: write mode 0 + read mode 0, all
     * planes enabled, no bit-mask, no rotate, no set/reset. */
    vga_idx_write(0x3CE, 0x00, 0x00);   /* set/reset = 0 */
    vga_idx_write(0x3CE, 0x01, 0x00);   /* enable set/reset = 0 */
    vga_idx_write(0x3CE, 0x03, 0x00);   /* rotate / op = 0 */
    vga_idx_write(0x3CE, 0x05, 0x00);   /* mode = 0 / 0 */
    vga_idx_write(0x3CE, 0x08, 0xFF);   /* bitmask = all 1 */
    vga_idx_write(0x3C4, 0x02, 0x0F);   /* map mask = all planes */

    /* The wrap test.  DI=0x8000 + CX=0x8000 + STOSW fill 0xAA byte
     * (high half of 0xAAAA ignored by 8-bit plane writes).  Normal
     * hardware: 32K iters, segment fully covered. */
    log_str(TAG); log_str("before-rep-stosw\n");
    rep_stosw_far(0xA000, 0x8000, 0x8000, 0xAAAA);
    log_str(TAG); log_str("after-rep-stosw\n");

    /* Read back via plane 0 read_map_select. */
    vga_idx_write(0x3CE, 0x04, 0x00);   /* read map select = plane 0 */
    vram = MK_FP(0xA000, 0x0000);

    log_str(TAG);
    log_str("off_0000="); log_hex8(vram[0x0000]);
    log_str(" off_2000="); log_hex8(vram[0x2000]);
    log_str(" off_4000="); log_hex8(vram[0x4000]);
    log_str(" off_6000="); log_hex8(vram[0x6000]);
    log_str(" off_7FFE="); log_hex8(vram[0x7FFE]);
    log_str(" off_8000="); log_hex8(vram[0x8000]);
    log_str(" off_A000="); log_hex8(vram[0xA000]);
    log_str(" off_C000="); log_hex8(vram[0xC000]);
    log_str(" off_FFFE="); log_hex8(vram[0xFFFE]);
    log_nl();

    int10_set_mode(0x03);

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
