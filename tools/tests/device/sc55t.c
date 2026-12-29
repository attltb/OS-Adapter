/*
 * tools/tests/device/sc55t.c
 *
 * Roland SC-55 on the MIDI cable (docs/device/DESIGN-DEVICE-OPTIONS.md §1.1.4).  The output is
 * audio.  Channel 1, 1.5 s per segment:
 *
 *   a4 · a5     piano, the pitch moves with the key
 *   gm41        program 40 (violin), a different sound on the same key
 *   drums       channel 10
 *   quiet       GS master volume 127 → 40 by SysEx (40 00 04), A4: much lower
 *   after       the same note once more, for the snapshot round trip
 */

#include <i86.h>
#include <dos.h>
#include "test_lib.h"

#define TAG "[SC55] "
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
#define GAP 54

int main(void)
{
    log_str(TAG); log_str("begin\n");
    mpu_cmd(0xFF);
    mpu_cmd(0x3F);

    mark("a4");  note(0, 69, SEG); wait_ticks(GAP);
    mark("a5");  note(0, 81, SEG); wait_ticks(GAP);
    m(0xC0); m(40);
    mark("violin"); note(0, 69, SEG); wait_ticks(GAP);
    m(0xC0); m(0);
    mark("drums");
    {
        unsigned int i;
        for (i = 0; i < 6; i++) note(9, 38, 4);
    }
    wait_ticks(GAP);

    /* GS DT1, 40 00 04 = master volume.  Checksum: 128 − (0x40+0+4+0x28) mod 128 */
    m(0xF0); m(0x41); m(0x10); m(0x42); m(0x12);
    m(0x40); m(0x00); m(0x04); m(0x28);
    m((unsigned char)((128 - ((0x40 + 0x00 + 0x04 + 0x28) & 0x7F)) & 0x7F));
    m(0xF7);
    wait_ticks(4);
    mark("quiet"); note(0, 69, SEG); wait_ticks(GAP);
    mark("after"); note(0, 69, SEG); wait_ticks(GAP);
    log_str(TAG); log_str("end\n");
    return 0;
}
