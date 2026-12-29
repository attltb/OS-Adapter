/*
 * tools/tests/portx.c
 *
 * OS Adapter Layer 2 scenario S52 — Port 0x92 + Port 0x80 register
 * surface.  Covers four ■구현 rows:
 *
 *   Port 0x92:
 *     Bit 1 A20 status (readback)            — readback semantic
 *     Bit 0 fast CPU reset (rising edge)     — already ✓L0 via
 *                                              "Reset 요청 소스" row
 *                                              (`0x92 bit 0 rising edge`)
 *                                              transitive
 *   Port 0x80:
 *     Write: 진단 코드 시리얼 로그            — host log `[POST] 0x..`
 *                                              via DBG_CLS_DMA
 *     DMA extra page 겸용                    — write/read roundtrip
 *
 * Phase A — Read 0x92 default state (expect 0x02 = A20 enabled, RST
 *           deasserted).
 * Phase B — Write 0x00 (clear all bits), readback (verify state
 *           stored — our impl preserves writes verbatim, A20 line
 *           still physically enabled by policy).
 * Phase C — Write 0x02 (restore default A20-enabled state).  Do NOT
 *           write bit 0 = 1 (would trigger reset; already covered).
 * Phase D — Write 0xA5 to 0x80, readback — verify DMA extra page
 *           semantic (port 0x80 stores in ext_page_reg[0]).  Host
 *           log captures `[POST] 0xa5` via DBG_CLS_DMA trace (gated
 *           OFF by default, enabled via `qctl log-class dma on`).
 *
 * 3-axis: ours expected PASS all phases.  Native QEMU may differ on
 * 0x80 readback (QEMU treats 0x80 as POST diag write-only, read =
 * 0xFF).  Bochs similar.  Documented in catalog.
 *
 * Filename `portx` is 5 chars — FAT 8.3 fit.
 */

#include <i86.h>
#include "test_lib.h"

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

#define TAG "[PORTX] "
static void log_tag(const char *k) { log_str(TAG); log_str(k); log_char('='); }

int main(void)
{
    unsigned char saved_92;
    unsigned char v;

    log_str(TAG); log_str("begin\n");

    /* Phase A — Read 0x92 default */
    saved_92 = in_byte(0x92);
    log_tag("p92_initial"); log_hex8(saved_92);
    log_str(" "); log_pass((saved_92 & 0x02) != 0); log_nl();

    /* Phase B — Write 0x00, readback */
    out_byte(0x92, 0x00);
    v = in_byte(0x92);
    log_tag("p92_after_clear"); log_hex8(v);
    log_str(" "); log_pass(v == 0x00); log_nl();

    /* Phase C — Restore A20-enabled state */
    out_byte(0x92, 0x02);
    v = in_byte(0x92);
    log_tag("p92_restored"); log_hex8(v);
    log_str(" "); log_pass(v == 0x02); log_nl();

    /* Phase D — 0x80 write/read (DMA extra page + POST diag) */
    out_byte(0x80, 0xA5);
    v = in_byte(0x80);
    log_tag("p80_writeback"); log_hex8(v);
    log_str(" "); log_pass(v == 0xA5); log_nl();
    /* The write also emits `[POST] 0xa5` via DBG_CLS_DMA trace
     * (visible in host log when class enabled). */

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
