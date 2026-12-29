/*
 * tools/tests/device/ddctest.c
 *
 * Monitor PnP: read the EDID the way a driver does — bit-banged I²C on the card's DDC
 * pins (Cirrus SR8 · Trio64 MMFF20 through the A000 window · ViRGE port E8h and MMFF20) — and ask the
 * VBE BIOS for it (4F15h).  Prints the bytes; the verdict is on the host (the two axes
 * have different built-in monitors, so they are compared with one seeded file).
 *
 * Built as DOS .COM (same fixture rule as sb16lvl.c).
 */

#include <i86.h>
#include <dos.h>
#include "test_lib.h"

#define TAG "[DDC] "

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

enum { CARD_NONE, CARD_CIRRUS, CARD_TRIO64, CARD_VIRGE };
static int g_card;
#define S3_REG (*(volatile unsigned char __far *)MK_FP(0xA000, 0xFF20))

static int pci_find(unsigned int vendor, unsigned int dev)
{
    union REGS r;
    r.x.ax = 0xB102; r.x.cx = dev; r.x.dx = vendor; r.x.si = 0;
    int86(0x1A, &r, &r);
    return !r.x.cflag;
}

static void crtc_w(unsigned char i, unsigned char v) { out_byte(0x3D4, i); out_byte(0x3D5, v); }

static void lines(int scl, int sda)
{
    unsigned char v;
    switch (g_card) {
    case CARD_CIRRUS:
        out_byte(0x3C4, 0x08); out_byte(0x3C5, (unsigned char)(0x40 | (sda ? 2 : 0) | (scl ? 1 : 0)));
        break;
    case CARD_TRIO64:
        v = (unsigned char)(0x10 | (sda ? 2 : 0) | (scl ? 1 : 0));
        S3_REG = v;
        break;
    default:
        v = (unsigned char)(0x10 | (sda ? 2 : 0) | (scl ? 1 : 0));
        out_byte(0xE8, v);
        break;
    }
}

static int sda_in(void)
{
    switch (g_card) {
    case CARD_CIRRUS: out_byte(0x3C4, 0x08); return (in_byte(0x3C5) & 0x80) != 0;
    case CARD_TRIO64: return (S3_REG & 0x08) != 0;
    default:          return (in_byte(0xE8) & 0x08) != 0;
    }
}

static void i2c_start(void) { lines(1, 1); lines(1, 0); lines(0, 0); }
static void i2c_stop(void)  { lines(0, 0); lines(1, 0); lines(1, 1); }

/* TRUE = the slave ACKed */
static int i2c_put(unsigned char b)
{
    int i, ack;
    for (i = 7; i >= 0; i--) {
        int bit = (b >> i) & 1;
        lines(0, bit); lines(1, bit); lines(0, bit);
    }
    lines(0, 1); lines(1, 1);
    ack = !sda_in();
    lines(0, 1);
    return ack;
}

static unsigned char i2c_get(int ack)
{
    int i;
    unsigned char b = 0;
    for (i = 0; i < 8; i++) {
        lines(0, 1); lines(1, 1);
        b = (unsigned char)((b << 1) | (sda_in() ? 1 : 0));
        lines(0, 1);
    }
    lines(0, ack ? 0 : 1); lines(1, ack ? 0 : 1); lines(0, 1);
    return b;
}

static unsigned char g_buf[256];

static void dump(const char *name, unsigned int n)
{
    unsigned int i, j;
    for (i = 0; i < n; i += 16) {
        log_str(TAG); log_str(name); log_str(" ");
        log_hex16(i); log_str(":");
        for (j = 0; j < 16; j++) { log_str(" "); log_hex8(g_buf[i + j]); }
        log_nl();
    }
}

static void kv(const char *k, unsigned int v)
{
    log_str(TAG); log_str(k); log_str("="); log_hex16(v); log_nl();
}

static void pins(void)
{
    unsigned int i, sum;

    /* A device nobody answers to. */
    i2c_start();
    kv("ack_52", i2c_put(0x52 << 1));
    i2c_stop();

    /* Random read from 0: address the part, set the pointer, restart for read. */
    i2c_start();
    kv("ack_50w", i2c_put(0x50 << 1));
    kv("ack_ptr", i2c_put(0));
    i2c_start();
    kv("ack_50r", i2c_put((0x50 << 1) | 1));
    for (i = 0; i < 256; i++)
        g_buf[i] = i2c_get(i != 255);
    i2c_stop();
    dump("pin", 256);
    sum = 0;
    for (i = 0; i < 128; i++) sum += g_buf[i];
    kv("sum_block0", sum & 0xFF);

    /* Pointer set to 8, stop, then a current-address read: the pointer survives a stop. */
    i2c_start(); (void)i2c_put(0x50 << 1); (void)i2c_put(8); i2c_stop();
    i2c_start(); (void)i2c_put((0x50 << 1) | 1);
    kv("byte8", i2c_get(0));
    i2c_stop();

    /* Read-only: a data byte after the pointer is not taken. */
    i2c_start(); (void)i2c_put(0x50 << 1); (void)i2c_put(0x00);
    kv("ack_data", i2c_put(0x55));
    i2c_stop();
}

static void vbe(void)
{
    union REGS r;
    struct SREGS s;
    unsigned int i;

    r.x.ax = 0x4F15; r.h.bl = 0; r.x.cx = 0; s.es = 0; r.x.di = 0;
    int86x(0x10, &r, &r, &s);
    kv("vbe_ax0", r.x.ax); kv("vbe_bx0", r.x.bx);

    for (i = 0; i < 128; i++) g_buf[i] = 0xEE;
    segread(&s);
    s.es = s.ds;
    r.x.ax = 0x4F15; r.h.bl = 1; r.x.cx = 0; r.x.dx = 0; r.x.di = FP_OFF((void __far *)g_buf);
    int86x(0x10, &r, &r, &s);
    kv("vbe_ax1", r.x.ax); kv("vbe_bx1", r.x.bx);
    dump("vbe", 16);

    /* The second block, and one past the file. */
    for (i = 0; i < 128; i++) g_buf[i] = 0xEE;
    r.x.ax = 0x4F15; r.h.bl = 1; r.x.cx = 0; r.x.dx = 1; r.x.di = FP_OFF((void __far *)g_buf);
    int86x(0x10, &r, &r, &s);
    kv("vbe_ax1_d1", r.x.ax);
    dump("vbe1", 16);
    for (i = 0; i < 128; i++) g_buf[i] = 0xEE;
    r.x.ax = 0x4F15; r.h.bl = 1; r.x.cx = 0; r.x.dx = 2; r.x.di = FP_OFF((void __far *)g_buf);
    int86x(0x10, &r, &r, &s);
    kv("vbe_ax1_d2", r.x.ax);
    dump("vbe2", 16);
}

int main(void)
{
    log_str(TAG); log_str("begin\n");
    if (pci_find(0x1013, 0x00B8))      g_card = CARD_CIRRUS;
    else if (pci_find(0x5333, 0x8811)) g_card = CARD_TRIO64;
    else if (pci_find(0x5333, 0x8A01)) g_card = CARD_VIRGE;
    kv("card", g_card);

    if (g_card == CARD_CIRRUS) { out_byte(0x3C4, 0x06); out_byte(0x3C5, 0x12); }
    if (g_card != CARD_CIRRUS && g_card != CARD_NONE) { crtc_w(0x38, 0x48); crtc_w(0x39, 0xA5); }
    /* The Trio64's MMFF20 lives in the Enhanced Commands file: CR40 b0 on, then the A000 window. */
    if (g_card == CARD_TRIO64) {
        out_byte(0x3D4, 0x40); out_byte(0x3D5, (unsigned char)(in_byte(0x3D5) | 0x01));
        out_byte(0x3D4, 0x53); out_byte(0x3D5, (unsigned char)(in_byte(0x3D5) | 0x10));
    }

    if (g_card != CARD_NONE) pins();

    /* The ViRGE again through MMFF20, the path the other axis decodes (A000 window, CR53). */
    if (g_card == CARD_VIRGE) {
        unsigned char keep;
        out_byte(0x3D4, 0x53); keep = in_byte(0x3D5); out_byte(0x3D5, (unsigned char)(keep | 0x18));
        g_card = CARD_TRIO64;
        log_str(TAG); log_str("virge mmio\n");
        pins();
        g_card = CARD_VIRGE;
        out_byte(0x3D4, 0x53); out_byte(0x3D5, keep);
    }

    if (g_card == CARD_TRIO64) {
        out_byte(0x3D4, 0x53); out_byte(0x3D5, (unsigned char)(in_byte(0x3D5) & ~0x10));
        out_byte(0x3D4, 0x40); out_byte(0x3D5, (unsigned char)(in_byte(0x3D5) & ~0x01));
    }
    vbe();

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
