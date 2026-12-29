/*
 * tools/tests/device/mt32t.c
 *
 * Roland MT-32 on the MIDI cable (docs/device/DESIGN-DEVICE-OPTIONS.md §1.1.3).  The output is
 * audio; the guest cannot hear (midisyn.c says why).  Segments, 1.5 s each, 1 s apart:
 *
 *   a4       part 1 (channel 2, the MT-32's default), program 0, A4
 *   a5       same, A5: the pitch moves with the key
 *   ch1      channel 1: an MT-32 has no part there, silence (a gap) — GM would sound
 *   quiet    master volume 100 → 50 by DT1 SysEx at 10 00 16, A4 again: lower
 *   drums    channel 10
 *   hold     a long A4 with SysEx still in force, for the snapshot round trip
 */

#include <i86.h>
#include <dos.h>
#include "test_lib.h"

#define TAG "[MT32] "
#define MPU_DATA 0x330
#define MPU_STAT 0x331

static unsigned long ticks(void) { return *(volatile unsigned long __far *)MK_FP(0x0040, 0x006C); }
static void wait_ticks(unsigned int n) { unsigned long t0 = ticks(); while (ticks() - t0 < n) { } }

static void mpu_cmd(unsigned char c)
{
    unsigned long n = 0x40000UL, m;
    while (n-- && (in_byte(MPU_STAT) & 0x40)) { }
    out_byte(MPU_STAT, c);
    for (m = 0; m < 0x40000UL; m++)
        if (!(in_byte(MPU_STAT) & 0x80)) { (void)in_byte(MPU_DATA); break; }
}

static void m(unsigned char b)
{
    unsigned long n = 0x40000UL;
    while (n-- && (in_byte(MPU_STAT) & 0x40)) { }
    out_byte(MPU_DATA, b);
}

static void note(unsigned char ch, unsigned char key, unsigned int hold)
{
    m((unsigned char)(0x90 | ch)); m(key); m(100);
    wait_ticks(hold);
    m((unsigned char)(0x90 | ch)); m(key); m(0);
}

static void mark(const char *s) { log_str(TAG); log_str("seg "); log_str(s); log_nl(); }

#define SEG 27
#define GAP 36                      /* the patch's release and reverb need room */

int main(void)
{
    log_str(TAG); log_str("begin\n");
    mpu_cmd(0xFF);
    mpu_cmd(0x3F);
    wait_ticks(36);                 /* the module's own start-up */

    m(0xC1); m(0);
    mark("a4");  note(1, 69, SEG); wait_ticks(GAP);
    mark("a5");  note(1, 81, SEG); wait_ticks(GAP);
    mark("ch1"); note(0, 69, SEG); wait_ticks(GAP);

    /* DT1, 10 00 16 = master volume, 50.  Checksum: 128 − (0x10+0+0x16+0x32) mod 128 */
    m(0xF0); m(0x41); m(0x10); m(0x16); m(0x12);
    m(0x10); m(0x00); m(0x16); m(0x32);
    m((unsigned char)((128 - ((0x10 + 0x00 + 0x16 + 0x32) & 0x7F)) & 0x7F));
    m(0xF7);
    wait_ticks(4);
    mark("quiet"); note(1, 69, SEG); wait_ticks(GAP);

    mark("drums");
    {
        unsigned int i;
        for (i = 0; i < 6; i++) note(9, 38, 4);
    }
    wait_ticks(GAP);

    mark("hold");
    m(0xE1); m(0); m(0x40);
    note(1, 69, 200);
    wait_ticks(GAP);
    log_str(TAG); log_str("end\n");
    return 0;
}
