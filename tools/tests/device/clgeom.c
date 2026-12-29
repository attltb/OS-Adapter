/*
 * tools/tests/device/clgeom.c
 *
 * Replay ONE vgafuzz case's register state and hold, so `[geom]` can be read
 * for it.
 *
 * WHY.  vgafuzz reports a case as a row of numbers; when our axis and the
 * oracle disagree on `dims` the row says WHICH case but not WHY, and the case
 * is buried 40..500 perturbations into a run that cannot be paused.  This sets
 * a base mode, writes the exact register values the row printed in `p=`, and
 * then loops — so the debug console's `shot` can dump the geometry chain for
 * that state on our axis, and 86Box can be photographed at the same point.
 *
 * The values below are vgafuzz case 040 (base svga640x8), whose `p=` reads
 *   SR01=09 SR04=02 SR07=87 GR05=40 GR06=0B GR0B=00
 *   CR09=46 CR13=1B CR14=00 CR17=E3 CR1B=22 CR0C=25 CR0D=00
 * — the PERT[] order in vgafuzz.c, NOT report_regs()'s.  (Reading it as the
 * latter is how the first analysis of this divergence went wrong: it made
 * SR07 look like 0x09 when it is 0x87.)
 *
 * Edit CASE_* below to replay a different row.
 */

#include <i86.h>
#include "test_lib.h"

#define TAG "[CLGEOM] "

#define CASE_VBE_MODE 0x0101u       /* base svga640x8 */

extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = "mov ax, 4F02h" "int 10h" parm [bx] value [ax];

static void reg_w(unsigned int iport, unsigned char idx, unsigned char val)
{
    out_byte(iport, idx);
    out_byte((unsigned int)(iport + 1), val);
}
static unsigned char reg_r(unsigned int iport, unsigned char idx)
{
    out_byte(iport, idx);
    return in_byte((unsigned int)(iport + 1));
}

/* vgafuzz PERT[] order — port, index, value. */
static const struct { unsigned int port; unsigned char idx, val; } CASE[] = {
    { 0x3C4, 0x01, 0x09 }, { 0x3C4, 0x04, 0x02 }, { 0x3C4, 0x07, 0x87 },
    { 0x3CE, 0x05, 0x40 }, { 0x3CE, 0x06, 0x0B }, { 0x3CE, 0x0B, 0x00 },
    { 0x3D4, 0x09, 0x46 }, { 0x3D4, 0x13, 0x1B }, { 0x3D4, 0x14, 0x00 },
    { 0x3D4, 0x17, 0xE3 }, { 0x3D4, 0x1B, 0x22 }, { 0x3D4, 0x0C, 0x25 },
    { 0x3D4, 0x0D, 0x00 },
};
#define CASE_N (sizeof CASE / sizeof CASE[0])

int main(void)
{
    unsigned int rc, i;

    log_str(TAG); log_str("base="); log_hex16(CASE_VBE_MODE); log_nl();
    rc = vbe_set_mode(CASE_VBE_MODE);
    log_str(TAG); log_str("rc="); log_hex16(rc); log_nl();
    if (rc != 0x004Fu) return 1;

    /* Cirrus extension unlock, then the case's writes. */
    reg_w(0x3C4, 0x06, 0x12);
    for (i = 0; i < CASE_N; i++)
        reg_w(CASE[i].port, CASE[i].idx, CASE[i].val);

    /* Read back what stuck — a register that ignores part of a write is itself
     * a difference, and vgafuzz prints the READ-BACK for the same reason. */
    log_str(TAG); log_str("readback=");
    for (i = 0; i < CASE_N; i++) {
        if (i) log_char('/');
        log_hex8(reg_r(CASE[i].port, CASE[i].idx));
    }
    log_nl();

    /* The hidden DAC gates the 8bpp-double-rate rule, and it is NOT perturbed
     * by vgafuzz — so whatever the base mode left is what decides. */
    (void)in_byte(0x3C8);
    (void)in_byte(0x3C6); (void)in_byte(0x3C6); (void)in_byte(0x3C6);
    log_str(TAG); log_str("hdr="); log_hex8(in_byte(0x3C6)); log_nl();
    (void)in_byte(0x3C8);

    log_str(TAG); log_str("held — dump geom now"); log_nl();
    for (;;) { }
}
