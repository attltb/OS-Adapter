/*
 * tools/tests/vgamode.c
 *
 * OS Adapter Layer 2 scenario S39 — legacy VGA graphics mode data path.
 *
 *   Phase A — Mode 13h chain-4 (320x200x8 packed)
 *   Phase B — Mode 12h planar (640x480x16-color, 4 planes) — per-plane
 *             write (Seq map_mask) + per-plane read (GC read_map_select)
 *   Phase C — CGA mode 0x06 (640x200x2)
 *   Phase D — Mode X (320x240x8 unchained, 4 planes)
 */

#include <i86.h>
#include "test_lib.h"

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [ax];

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

extern unsigned char vga_idx_read(unsigned int idx_port, unsigned char idx);
#pragma aux vga_idx_read =        \
    "out dx, al"                   \
    "inc dx"                       \
    "in  al, dx"                   \
    parm [dx] [al]                 \
    value [al]                     \
    modify [ax dx];

#define VGA_SEQ_INDEX 0x3C4
#define VGA_GC_INDEX  0x3CE

#define TAG "[VGAMODE] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

static unsigned char patt(unsigned int seed, unsigned int offset)
{
    return (unsigned char)((seed * 0x55) ^ (offset & 0xFF));
}

#define MODE13H_STRIDE 1024U
#define MODE13H_LIMIT  0xFA00U

static unsigned int phase_a(void)
{
    unsigned char __far *vram = MK_FP(0xA000, 0x0000);
    unsigned int offset, mismatches = 0;

    int10_set_mode(0x13);

    for (offset = 0; offset < MODE13H_LIMIT; offset += MODE13H_STRIDE)
        vram[offset] = patt(0xA0, offset);

    for (offset = 0; offset < MODE13H_LIMIT; offset += MODE13H_STRIDE) {
        if (vram[offset] != patt(0xA0, offset)) mismatches++;
    }

    int10_set_mode(0x03);
    return mismatches;
}

static unsigned int phase_b(unsigned char *out_reads)
{
    unsigned char __far *vram = MK_FP(0xA000, 0x0000);
    unsigned int p, mismatches = 0;
    static const unsigned char plane_value[4] = { 0x55, 0xAA, 0xCC, 0x33 };

    int10_set_mode(0x12);

    vga_idx_write(VGA_GC_INDEX, 0x00, 0x00);
    vga_idx_write(VGA_GC_INDEX, 0x01, 0x00);
    vga_idx_write(VGA_GC_INDEX, 0x03, 0x00);
    vga_idx_write(VGA_GC_INDEX, 0x05, 0x00);
    vga_idx_write(VGA_GC_INDEX, 0x08, 0xFF);

    for (p = 0; p < 4; p++) {
        vga_idx_write(VGA_SEQ_INDEX, 0x02, (unsigned char)(1u << p));
        vram[0] = plane_value[p];
    }

    vga_idx_write(VGA_SEQ_INDEX, 0x02, 0x0F);
    (void)vram[0];

    for (p = 0; p < 4; p++) {
        vga_idx_write(VGA_GC_INDEX, 0x04, (unsigned char)p);
        out_reads[p] = vram[0];
        if (out_reads[p] != plane_value[p]) mismatches++;
    }

    int10_set_mode(0x03);
    return mismatches;
}

#define CGA_STRIDE 1024U
#define CGA_LIMIT  0x3F00U

static unsigned int phase_c(void)
{
    unsigned char __far *vram = MK_FP(0xB800, 0x0000);
    unsigned int offset, mismatches = 0;

    int10_set_mode(0x06);

    for (offset = 0; offset < CGA_LIMIT; offset += CGA_STRIDE)
        vram[offset] = patt(0xC0, offset);

    for (offset = 0; offset < CGA_LIMIT; offset += CGA_STRIDE) {
        if (vram[offset] != patt(0xC0, offset)) mismatches++;
    }

    int10_set_mode(0x03);
    return mismatches;
}

static unsigned int phase_d(unsigned char *out_reads)
{
    unsigned char __far *vram = MK_FP(0xA000, 0x0000);
    unsigned int p, mismatches = 0;
    static const unsigned char plane_value[4] = { 0x11, 0x22, 0x44, 0x88 };
    unsigned char seq_mem_mode;

    int10_set_mode(0x13);

    seq_mem_mode = vga_idx_read(VGA_SEQ_INDEX, 0x04);
    vga_idx_write(VGA_SEQ_INDEX, 0x04, (unsigned char)(seq_mem_mode & ~0x08));

    vga_idx_write(VGA_GC_INDEX, 0x00, 0x00);
    vga_idx_write(VGA_GC_INDEX, 0x01, 0x00);
    vga_idx_write(VGA_GC_INDEX, 0x03, 0x00);
    vga_idx_write(VGA_GC_INDEX, 0x05, 0x00);
    vga_idx_write(VGA_GC_INDEX, 0x08, 0xFF);

    for (p = 0; p < 4; p++) {
        vga_idx_write(VGA_SEQ_INDEX, 0x02, (unsigned char)(1u << p));
        vram[0] = plane_value[p];
    }

    vga_idx_write(VGA_SEQ_INDEX, 0x02, 0x0F);
    (void)vram[0];

    for (p = 0; p < 4; p++) {
        vga_idx_write(VGA_GC_INDEX, 0x04, (unsigned char)p);
        out_reads[p] = vram[0];
        if (out_reads[p] != plane_value[p]) mismatches++;
    }

    int10_set_mode(0x03);
    return mismatches;
}

int main(void)
{
    unsigned int a_mm, b_mm, c_mm, d_mm;
    unsigned char b_reads[4], d_reads[4];

    log_str(TAG); log_str("begin\n");

    a_mm = phase_a();
    log_tag("mode13_chain4_linear");
    log_str("mismatches="); log_dec(a_mm);
    log_str(" "); log_pass(a_mm == 0);
    log_nl();

    b_mm = phase_b(b_reads);
    log_tag("mode12_planar_reads");
    log_str("p0="); log_hex8(b_reads[0]);
    log_str(" p1="); log_hex8(b_reads[1]);
    log_str(" p2="); log_hex8(b_reads[2]);
    log_str(" p3="); log_hex8(b_reads[3]);
    log_nl();
    log_tag("mode12_planar");
    log_str("mismatches="); log_dec(b_mm);
    log_str(" "); log_pass(b_mm == 0);
    log_nl();

    c_mm = phase_c();
    log_tag("cga_06_linear");
    log_str("mismatches="); log_dec(c_mm);
    log_str(" "); log_pass(c_mm == 0);
    log_nl();

    d_mm = phase_d(d_reads);
    log_tag("mode_x_reads");
    log_str("p0="); log_hex8(d_reads[0]);
    log_str(" p1="); log_hex8(d_reads[1]);
    log_str(" p2="); log_hex8(d_reads[2]);
    log_str(" p3="); log_hex8(d_reads[3]);
    log_nl();
    log_tag("mode_x");
    log_str("mismatches="); log_dec(d_mm);
    log_str(" "); log_pass(d_mm == 0);
    log_nl();

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
