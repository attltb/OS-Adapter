/*
 * tools/tests/device/vbeinfo.c
 *
 * VBE information dump — the FULL 4F00 controller block and the FULL 4F01
 * ModeInfoBlock of every mode the BIOS advertises (plus the standard VESA
 * numbers 100h-11Bh), and for each advertised mode the state the hardware is
 * actually left in after 4F02.  Byte-for-byte, so a host-side comparator
 * (tools/vbeinfo-diff.py) can line two VGA BIOSes up field by field.
 *
 * The axis it exists for: the same machine with OUR SeaVGABIOS and with the
 * card's REAL ROM (`video_bios = real`).  The hardware is identical, so every
 * difference is the BIOS's own promise.  The ROM is the reference — it is the
 * part we are pretending to be.
 *
 * The ST lines also judge each BIOS against ITSELF: the window granularity it
 * reports in 4F01 must be the unit the hardware banks in after 4F02 (Cirrus
 * GR0B bit 5: 16KB, else 4KB) — the Bolitare 800x600x24 bands were exactly a
 * BIOS reporting 4KB while its mode table had set 16KB.
 *
 * Output: port 0xE9 (log_char), one record per line, all hex:
 *   VBI <off> <32 bytes>               4F00 block (512 B)
 *   ML  <mode> <mode> ...              advertised list (16 per line)
 *   MI  <mode> rc=<ax> <off> <32 B>    4F01 block (256 B, 8 lines)
 *   ST  <mode> rc=<ax> cur=<4F03 bx> gr0b=<..> gr09=<..> slrc=<4F06 ax> bpl=<..> px=<..> lines=<..>
 *       wrc=<4F05 ax> win=<4F05 dx>
 * Ends with mode 3 restored and "[VBEINFO] end".
 */

#include <i86.h>
#include "test_lib.h"

#define TAG "[VBEINFO] "

extern unsigned int vbe_get_info(unsigned int es_seg, unsigned int di_off);
#pragma aux vbe_get_info = "push ds" "push si" "mov ax, 4F00h" "int 10h" "pop si" "pop ds" \
    parm [es] [di] value [ax] modify [ax bx cx dx];

extern unsigned int vbe_get_mode_info(unsigned int mode, unsigned int es_seg,
                                      unsigned int di_off);
#pragma aux vbe_get_mode_info = "push ds" "push si" "mov ax, 4F01h" "int 10h" "pop si" "pop ds" \
    parm [cx] [es] [di] value [ax] modify [ax bx cx dx];

extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = "push ds" "push es" "push si" "push di" "mov ax, 4F02h" "int 10h" \
    "pop di" "pop si" "pop es" "pop ds" parm [bx] value [ax] modify [ax bx cx dx];

extern unsigned int vbe_cur_mode(void);
#pragma aux vbe_cur_mode = "push ds" "push es" "push si" "push di" "mov ax, 4F03h" "int 10h" \
    "pop di" "pop si" "pop es" "pop ds" value [bx] modify [ax bx cx dx];

/* 4F06 BL=01h (get logical scan line length): AX = status, BX = bytes, CX = pixels, DX = lines */
extern unsigned int vbe_sl_ax(void);
#pragma aux vbe_sl_ax = "push ds" "push es" "push si" "push di" "mov ax, 4F06h" "mov bl, 1" \
    "int 10h" "pop di" "pop si" "pop es" "pop ds" value [ax] modify [ax bx cx dx];
extern unsigned int vbe_sl_bx(void);
#pragma aux vbe_sl_bx = "push ds" "push es" "push si" "push di" "mov ax, 4F06h" "mov bl, 1" \
    "int 10h" "pop di" "pop si" "pop es" "pop ds" value [bx] modify [ax bx cx dx];
extern unsigned int vbe_sl_cx(void);
#pragma aux vbe_sl_cx = "push ds" "push es" "push si" "push di" "mov ax, 4F06h" "mov bl, 1" \
    "int 10h" "pop di" "pop si" "pop es" "pop ds" value [cx] modify [ax bx cx dx];
extern unsigned int vbe_sl_dx(void);
#pragma aux vbe_sl_dx = "push ds" "push es" "push si" "push di" "mov ax, 4F06h" "mov bl, 1" \
    "int 10h" "pop di" "pop si" "pop es" "pop ds" value [dx] modify [ax bx cx dx];

/* 4F05 BH=01h BL=00h (get window A position): AX = status, DX = position */
extern unsigned int vbe_win_ax(void);
#pragma aux vbe_win_ax = "push ds" "push es" "push si" "push di" "mov ax, 4F05h" "mov bx, 0100h" \
    "int 10h" "pop di" "pop si" "pop es" "pop ds" value [ax] modify [ax bx cx dx];
extern unsigned int vbe_win_get(void);
#pragma aux vbe_win_get = "push ds" "push es" "push si" "push di" "mov ax, 4F05h" "mov bx, 0100h" \
    "int 10h" "pop di" "pop si" "pop es" "pop ds" value [dx] modify [ax bx cx dx];

extern void set_mode3(void);
#pragma aux set_mode3 = "push ds" "push es" "push si" "push di" "mov ax, 0003h" "int 10h" \
    "pop di" "pop si" "pop es" "pop ds" modify [ax bx cx dx];

static unsigned char vbi[512];
static unsigned char mib[256];
static unsigned int  modes[160];
static unsigned int  nmodes;

static void hexn(unsigned long v, unsigned int d)
{
    static const char H[] = "0123456789ABCDEF";
    while (d--) log_char(H[(unsigned int)((v >> (d * 4)) & 0xF)]);
}
static void dump(const char *tag, const unsigned char *b, unsigned int n,
                 int has_mode, unsigned int mode, unsigned int rc)
{
    unsigned int off, i;
    for (off = 0; off < n; off += 32) {
        log_str(tag);
        if (has_mode) { hexn(mode, 4); log_str(" rc="); hexn(rc, 4); log_char(' '); }
        hexn(off, 3); log_char(' ');
        for (i = 0; i < 32; i++) hexn(b[off + i], 2);
        log_char('\n');
    }
}
static unsigned char gr_read(unsigned char idx)
{
    out_byte(0x3CE, idx);
    return in_byte(0x3CF);
}
static int listed(unsigned int m)
{
    unsigned int i;
    for (i = 0; i < nmodes; i++) if (modes[i] == m) return 1;
    return 0;
}

int main(void)
{
    unsigned int i, rc, m;
    unsigned int __far *p;
    unsigned long ml;

    log_str(TAG); log_str("begin\n");

    /* ---- 4F00 ---- */
    for (i = 0; i < 512; i++) vbi[i] = 0;
    vbi[0] = 'V'; vbi[1] = 'B'; vbi[2] = 'E'; vbi[3] = '2';
    rc = vbe_get_info(read_ds(), (unsigned int)(void __near *)vbi);
    log_str("4F00 rc="); hexn(rc, 4); log_char('\n');
    dump("VBI ", vbi, 512, 0, 0, 0);

    /* ---- the advertised list (copied out: later calls may reuse the block) ---- */
    nmodes = 0;
    if (rc == 0x004F) {
        ml = (unsigned long)vbi[14] | ((unsigned long)vbi[15] << 8)
           | ((unsigned long)vbi[16] << 16) | ((unsigned long)vbi[17] << 24);
        p = MK_FP((unsigned int)(ml >> 16), (unsigned int)ml);
        while (nmodes < 160 && *p != 0xFFFF) modes[nmodes++] = *p++;
    }
    for (i = 0; i < nmodes; i++) {
        if ((i % 16) == 0) log_str("ML ");
        hexn(modes[i], 4); log_char(' ');
        if ((i % 16) == 15 || i + 1 == nmodes) log_char('\n');
    }
    log_str("NM "); hexn(nmodes, 4); log_char('\n');

    /* ---- 4F01: every listed mode + the standard VESA numbers ---- */
    for (i = 0; i < nmodes + 0x1C; i++) {
        m = (i < nmodes) ? modes[i] : 0x100 + (i - nmodes);
        if (i >= nmodes && listed(m)) continue;
        { unsigned int k; for (k = 0; k < 256; k++) mib[k] = 0; }
        rc = vbe_get_mode_info(m, read_ds(), (unsigned int)(void __near *)mib);
        dump("MI ", mib, 256, 1, m, rc);
    }

    /* ---- 4F02 each listed mode the BIOS calls supported; read back the hardware ---- */
    for (i = 0; i < nmodes; i++) {
        m = modes[i];
        { unsigned int k; for (k = 0; k < 256; k++) mib[k] = 0; }
        rc = vbe_get_mode_info(m, read_ds(), (unsigned int)(void __near *)mib);
        if (rc != 0x004F || !(mib[0] & 1)) continue;
        rc = vbe_set_mode(m | 0x8000);               /* don't clear — speed only */
        log_str("ST "); hexn(m, 4); log_str(" rc="); hexn(rc, 4);
        log_str(" cur="); hexn(vbe_cur_mode(), 4);
        log_str(" gr0b="); hexn(gr_read(0x0B), 2);
        log_str(" gr09="); hexn(gr_read(0x09), 2);
        log_str(" slrc="); hexn(vbe_sl_ax(), 4);
        log_str(" bpl=");  hexn(vbe_sl_bx(), 4);
        log_str(" px=");   hexn(vbe_sl_cx(), 4);
        log_str(" lines=");hexn(vbe_sl_dx(), 4);
        log_str(" wrc=");  hexn(vbe_win_ax(), 4);
        log_str(" win=");  hexn(vbe_win_get(), 4);
        log_char('\n');
    }

    /* ---- 같은 모드에 LFB 비트(D14)를 켠 4F02 — VBE 1.2 ROM 이 받나 · 거절하나 (IVAN 이 0x4065 를 낸다) ---- */
    for (i = 0; i < nmodes; i++) {
        m = modes[i];
        { unsigned int k; for (k = 0; k < 256; k++) mib[k] = 0; }
        rc = vbe_get_mode_info(m, read_ds(), (unsigned int)(void __near *)mib);
        if (rc != 0x004F || !(mib[0] & 1)) continue;
        set_mode3();
        rc = vbe_set_mode(m | 0xC000);               /* LFB · don't clear */
        log_str("LF "); hexn(m, 4); log_str(" rc="); hexn(rc, 4);
        log_str(" cur="); hexn(vbe_cur_mode(), 4);
        log_str(" wrc="); hexn(vbe_win_ax(), 4);
        log_char('\n');
    }
    /* 같은 것을 목록 밖 카드 고유 번호(0x14..0x7F — 4F01 이 «지원» 이라 답하는 것)에도 — IVAN 은 0x4065 */
    for (m = 0x14; m < 0x80; m++) {
        if (listed(m)) continue;
        { unsigned int k; for (k = 0; k < 256; k++) mib[k] = 0; }
        rc = vbe_get_mode_info(m, read_ds(), (unsigned int)(void __near *)mib);
        if (rc != 0x004F || !(mib[0] & 1)) continue;
        set_mode3();
        rc = vbe_set_mode(m | 0xC000);
        log_str("LF "); hexn(m, 4); log_str(" rc="); hexn(rc, 4);
        log_str(" cur="); hexn(vbe_cur_mode(), 4);
        log_str(" wrc="); hexn(vbe_win_ax(), 4);
        log_char('\n');
    }

    set_mode3();
    log_str(TAG); log_str("end\n");
    return 0;
}
