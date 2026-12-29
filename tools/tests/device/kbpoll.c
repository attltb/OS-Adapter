/*
 * tools/tests/kbpoll.c
 *
 * Real-mode keyboard-poll loop for the hybrid-JIT IRQ-delivery
 * test (DESIGN-JIT §3 — real-mode vectoring).
 *
 * Polls the BIOS keyboard buffer (0x40:0x1A head / 0x40:0x1C tail) DIRECTLY
 * — not via INT 16h — so under sustained JIT the loop runs on the JIT,
 * and a keypress only reaches the buffer if the JIT delivers IRQ1 ->
 * the BIOS INT 9 handler (interpreted) -> the buffer.  Each consumed key's
 * ASCII byte is emitted to debug port 0xE9 (host.log), proving end-to-end
 * real-mode IRQ vectoring.
 *
 * Must run in REAL MODE (FDCONFIG menu 4/5 — no JEMMEX): under V86 the
 * JIT does not deliver IRQs yet (that is a later increment).
 */
#include <i86.h>

void main(void)
{
    unsigned short __far *bda = (unsigned short __far *)MK_FP(0x0040, 0x0000);
    unsigned       head;
    unsigned short key;
    for (;;) {
        head = bda[13];                 /* 0x1A head */
        if (head == bda[14]) continue;  /* 0x1C tail; equal -> empty */
        key  = bda[head >> 1];          /* AL = ASCII, AH = scancode */
        outp(0xE9, (unsigned char)key); /* emit ASCII to debug port */
        head += 2;
        if (head >= 0x3E) head = 0x1E;  /* ring wrap (buffer 0x1E..0x3D) */
        bda[13] = head;                  /* advance head (consume) */
    }
}
