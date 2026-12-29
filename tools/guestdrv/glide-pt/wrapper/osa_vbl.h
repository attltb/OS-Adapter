/* osa_vbl.h — §vbl (SPEC-GLIDE-PT §8): grBufferSwap(n) waits for the retraces of the guest's display, for every Glide DLL and
 * the DOS OVL (OPENGL32.DLL has the same wait in mesa/osa_mesa.h).  The includer defines, before this file:
 * osaHdr · H_FLAGS · OSA_VBL_TICK() · OSA_VBL_200MS (in those ticks) · OSA_VBL_PAUSE.
 *   Before the swap: wait until the display has moved n retraces past the last swap — a program slower than the display never
 *   waits, and no frame is replaced unseen.  A host without the flag: returns 0 = the caller keeps qemu-3dfx's tick limit. */
#define OSA_FLAG_VBL 4u                  /* header flags bit 2 */
#define H_VBL        (0x1A8 >> 2)        /* the host adds 1 at every retrace */
static uint32_t osaVblLast;
static int osaVblOff;                    /* the host runs swaps with interval 0 (OSA_GLIDE_VSYNCOFF) */
static int osaVblWait(uint32_t n)
{
    uint32_t t0;
    if (!osaHdr || !(osaHdr[H_FLAGS] & OSA_FLAG_VBL)) return 0;
    if (n > 4) n = 4;
    if (n && !osaVblOff) {
        t0 = OSA_VBL_TICK();
        while (osaHdr[H_VBL] - osaVblLast < n && (uint32_t)(OSA_VBL_TICK() - t0) < OSA_VBL_200MS)   /* the display is off or between modes */
            OSA_VBL_PAUSE;
    }
    osaVblLast = osaHdr[H_VBL];
    return 1;
}
