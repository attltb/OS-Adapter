/*
 * tools/tests/xmstest.c
 *
 * OS Adapter Layer 2 scenario S8 — XMS API surface under JEMMEX.
 *
 * Built as a DOS .COM (tiny memory model, OpenWatcom).  Invoked from
 * FDAUTO.BAT after JEMMEX has loaded.  Each XMS call's outcome is
 * reported to the host via OUT 0xE9 (debug-port LOG).  After the
 * report, OUT 0x8A00 (word 0x8AE0) halts the guest so the host can
 * collect host.log identically on all three axes.
 *
 * Log line format (single line per call):
 *
 *   [XMSTEST] <key>=<value> [...]
 *
 * The `[XMSTEST]` prefix lets the host-side diff filter to just these
 * lines, masking out lines from the rest of the boot/runtime path.
 *
 * 3-way axes must produce identical [XMSTEST] lines for the
 * deterministic keys: function-call success flags, error codes, A20
 * states, version BCD, lock linear-addr.  Memory-size keys (free /
 * total) may differ across axes if RAM is sized differently; the
 * comparison has to normalize those.
 *
 * NB: Watcom inline asm via #pragma aux requires the helper functions
 * below.  `_asm{}` blocks are avoided so the file builds cleanly with
 * the project's pinned OW version.
 */

#include <i86.h>    /* MK_FP, FP_SEG, FP_OFF */
#include "test_lib.h"

/* =====================================================================
 * Globals used as a uniform IN/OUT channel for XMS calls.
 *
 * Watcom's #pragma aux can only return one value through a register;
 * XMS calls often return AX + BL + DX (and sometimes DX:BX as a linear
 * address).  Stuffing them through file-scope globals avoids fragile
 * multi-output linkage.  The .COM is single-threaded so this is safe.
 * =====================================================================
 */

unsigned char   xms_ah;            /* IN: function (00, 05, 08, ...) */
unsigned char   xms_bl;            /* IN: secondary (e.g. handle for 0Eh) */
unsigned int    xms_dx_in;         /* IN: size in KB / handle */
unsigned int    xms_si_in;         /* IN: pointer (Func 0Bh struct) */

unsigned int    xms_ax_out;        /* OUT: success flag (1=ok) */
unsigned int    xms_bx_out;        /* OUT: secondary out */
unsigned int    xms_dx_out;        /* OUT: handle / value */
unsigned int    xms_cx_out;        /* OUT: HMA exists (Func 0) */

/* XMS entry as a single 4-byte slot — `unsigned int off; unsigned int seg;`
 * looks contiguous in source but Watcom's BSS allocator is free to
 * reorder/pack BSS globals; the `call dword ptr [xms_entry_off]` in
 * dispatch_raw reads 4 contiguous bytes (low=off, high=seg) and lands on
 * 0000:off if the high half belongs to some other variable.  A far-pointer
 * single declaration guarantees the 4-byte layout. */
void (__far *xms_entry)(void);

/* =====================================================================
 * XMS detection — INT 2Fh AX=4300h / AX=4310h.
 * =====================================================================
 */

extern unsigned char xms_int2f_check(void);
#pragma aux xms_int2f_check = \
    "mov ax, 4300h"            \
    "int 2Fh"                  \
    value [al]                 \
    modify [ax];

extern void xms_int2f_get_entry(void);
#pragma aux xms_int2f_get_entry =        \
    "mov ax, 4310h"                       \
    "int 2Fh"                             \
    "mov word ptr [xms_entry], bx"        \
    "mov word ptr [xms_entry + 2], es"    \
    modify [ax bx es];

/* =====================================================================
 * The XMS dispatch — calls [xms_entry_off:xms_entry_seg] FAR.
 *
 * Inputs read from globals xms_ah / xms_bl / xms_dx_in / xms_si_in.
 * Outputs into xms_ax_out / xms_bx_out / xms_dx_out / xms_cx_out.
 *
 * We push DS so DS is preserved across the call (JEMMEX may not
 * preserve it; XMS spec only guarantees CS/SS/SP/BP).
 * =====================================================================
 */

extern void xms_dispatch_raw(void);
#pragma aux xms_dispatch_raw =          \
    "push ds"                            \
    "mov ah, byte ptr [xms_ah]"          \
    "mov bl, byte ptr [xms_bl]"          \
    "mov dx, word ptr [xms_dx_in]"       \
    "mov si, word ptr [xms_si_in]"       \
    "call dword ptr [xms_entry]"         \
    "pop ds"                             \
    "mov word ptr [xms_ax_out], ax"      \
    "mov word ptr [xms_bx_out], bx"      \
    "mov word ptr [xms_dx_out], dx"      \
    "mov word ptr [xms_cx_out], cx"      \
    modify [ax bx cx dx si di es];

static void xms_call(unsigned char ah, unsigned char bl,
                     unsigned int dx_in, unsigned int si_in)
{
    xms_ah = ah;
    xms_bl = bl;
    xms_dx_in = dx_in;
    xms_si_in = si_in;
    xms_dispatch_raw();
}

/* =====================================================================
 * XMS Function 0Bh (Move Extended Memory) — struct passed at DS:SI.
 *
 * Layout per XMS 3.0 spec:
 *   00 dword  Length in bytes (even)
 *   04 word   Source handle  (0 = conv mem; segment:offset in offset)
 *   06 dword  Source offset
 *   0A word   Dest handle
 *   0C dword  Dest offset
 * =====================================================================
 */

typedef struct {
    unsigned long  length;
    unsigned int   src_handle;
    unsigned long  src_offset;
    unsigned int   dst_handle;
    unsigned long  dst_offset;
} xms_move_t;

/* =====================================================================
 * Test scaffolding — one line per check.
 * =====================================================================
 */

#define TAG "[XMSTEST] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

/* =====================================================================
 * main — sequential test of the XMS API surface.
 *
 * Order:
 *   1. Detect XMS (INT 2Fh).
 *   2. Get entry point.
 *   3. Func 00h   — version.
 *   4. Func 08h   — query free.
 *   5. Func 07h   — query A20 (before any local toggle).
 *   6. Func 05h   — local enable A20.
 *   7. Func 07h   — query A20 (should be on).
 *   8. Func 09h   — allocate 64 KB EMB.
 *   9. Func 0Ch   — lock EMB → linear address.
 *  10. Func 0Bh   — move from conv buffer into EMB, then back, verify.
 *  11. Func 0Dh   — unlock EMB.
 *  12. Func 0Ah   — free EMB.
 *  13. Func 06h   — local disable A20.
 * =====================================================================
 */

/* 64 KB EMB allocation size — small enough to fit even in low-memory
 * configs but large enough to exercise multi-paragraph move. */
#define EMB_SIZE_KB     64u
#define MOVE_BYTES      512u  /* one sector; even count required */

static char conv_src[MOVE_BYTES];
static char conv_dst[MOVE_BYTES];

static int memcmp_conv(const char *a, const char *b, unsigned int n)
{
    while (n--) {
        if (*a != *b) return 1;
        a++; b++;
    }
    return 0;
}

static void fill_pattern(char *p, unsigned int n)
{
    unsigned int i;
    for (i = 0; i < n; i++)
        p[i] = (char)(0xA5 ^ (i & 0xFF));
}

static void zero_buf(char *p, unsigned int n)
{
    while (n--) *p++ = 0;
}

int main(void)
{
    unsigned char detect;
    unsigned int  handle;
    xms_move_t    mv;
    unsigned long lin_addr;
    int           a20_before, a20_after_enable;

    log_str(TAG); log_str("begin\n");

    /* 1. Detect XMS */
    detect = xms_int2f_check();
    log_tag("detect"); log_str("al="); log_hex8(detect);
    log_str(" expect=80 "); log_pass(detect == 0x80); log_nl();
    if (detect != 0x80) goto end;

    /* 2. Get entry */
    xms_int2f_get_entry();
    log_tag("entry"); log_str("seg="); log_hex16(FP_SEG(xms_entry));
    log_str(" off="); log_hex16(FP_OFF(xms_entry));
    log_str(" "); log_pass(xms_entry != 0); log_nl();
    if (xms_entry == 0) goto end;

    /* 3. Func 00h — Get version */
    xms_call(0x00, 0, 0, 0);
    log_tag("ver"); log_str("ax="); log_hex16(xms_ax_out);
    log_str(" bx="); log_hex16(xms_bx_out);
    log_str(" hma="); log_hex16(xms_dx_out); log_nl();

    /* 4. Func 08h — Query free EM */
    xms_call(0x08, 0, 0, 0);
    log_tag("free"); log_str("largest_kb="); log_dec(xms_ax_out);
    log_str(" total_kb="); log_dec(xms_dx_out);
    log_str(" err="); log_hex8((unsigned char)xms_bx_out); log_nl();

    /* 5. Func 07h — Query A20 (initial) */
    xms_call(0x07, 0, 0, 0);
    a20_before = (xms_ax_out & 1) != 0;
    log_tag("a20_query_before"); log_str("on="); log_dec(a20_before); log_nl();

    /* 6. Func 05h — Local enable A20 */
    xms_call(0x05, 0, 0, 0);
    log_tag("a20_local_enable"); log_str(" "); log_pass(xms_ax_out == 1);
    log_str(" err="); log_hex8((unsigned char)xms_bx_out); log_nl();

    /* 7. Func 07h — Query A20 (after enable) */
    xms_call(0x07, 0, 0, 0);
    a20_after_enable = (xms_ax_out & 1) != 0;
    log_tag("a20_query_after_enable"); log_str("on=");
    log_dec(a20_after_enable);
    log_str(" "); log_pass(a20_after_enable); log_nl();

    /* 8. Func 09h — Alloc 64 KB EMB */
    xms_call(0x09, 0, EMB_SIZE_KB, 0);
    log_tag("alloc_emb"); log_str("size_kb="); log_dec(EMB_SIZE_KB);
    log_str(" handle="); log_hex16(xms_dx_out);
    log_str(" "); log_pass(xms_ax_out == 1);
    log_str(" err="); log_hex8((unsigned char)xms_bx_out); log_nl();
    if (xms_ax_out != 1) goto a20_disable;
    handle = xms_dx_out;

    /* 9. Func 0Ch — Lock EMB → linear address (DX:BX) */
    xms_call(0x0C, 0, handle, 0);
    lin_addr = ((unsigned long)xms_dx_out << 16) | xms_bx_out;
    log_tag("lock_emb"); log_str("lin="); log_hex32(lin_addr);
    log_str(" "); log_pass(xms_ax_out == 1);
    log_str(" err="); log_hex8((unsigned char)xms_bx_out); log_nl();

    /* 10. Func 0Bh — move pattern conv→EMB then EMB→conv, verify */
    fill_pattern(conv_src, MOVE_BYTES);
    zero_buf(conv_dst, MOVE_BYTES);

    mv.length     = MOVE_BYTES;
    mv.src_handle = 0;  /* 0 = conv mem; offset = FAR ptr (off:seg) */
    mv.src_offset = ((unsigned long)read_ds() << 16) | (unsigned int)conv_src;
    mv.dst_handle = handle;
    mv.dst_offset = 0;
    xms_call(0x0B, 0, 0, FP_OFF(&mv));
    log_tag("move_conv_to_emb"); log_str(" "); log_pass(xms_ax_out == 1);
    log_str(" err="); log_hex8((unsigned char)xms_bx_out); log_nl();

    mv.length     = MOVE_BYTES;
    mv.src_handle = handle;
    mv.src_offset = 0;
    mv.dst_handle = 0;
    mv.dst_offset = ((unsigned long)read_ds() << 16) | (unsigned int)conv_dst;
    xms_call(0x0B, 0, 0, FP_OFF(&mv));
    log_tag("move_emb_to_conv"); log_str(" "); log_pass(xms_ax_out == 1);
    log_str(" err="); log_hex8((unsigned char)xms_bx_out); log_nl();

    log_tag("move_roundtrip");
    log_str(" "); log_pass(memcmp_conv(conv_src, conv_dst, MOVE_BYTES) == 0);
    log_nl();

    /* 11. Func 0Dh — unlock EMB */
    xms_call(0x0D, 0, handle, 0);
    log_tag("unlock_emb"); log_str(" "); log_pass(xms_ax_out == 1);
    log_str(" err="); log_hex8((unsigned char)xms_bx_out); log_nl();

    /* 12. Func 0Ah — free EMB */
    xms_call(0x0A, 0, handle, 0);
    log_tag("free_emb"); log_str(" "); log_pass(xms_ax_out == 1);
    log_str(" err="); log_hex8((unsigned char)xms_bx_out); log_nl();

a20_disable:
    /* 13. Func 06h — local disable A20 */
    xms_call(0x06, 0, 0, 0);
    log_tag("a20_local_disable"); log_str(" "); log_pass(xms_ax_out == 1);
    log_str(" err="); log_hex8((unsigned char)xms_bx_out); log_nl();

end:
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
