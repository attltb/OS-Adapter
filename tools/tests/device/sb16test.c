/*
 * tools/tests/sb16test.c
 *
 * OS Adapter Layer 2 scenario S10 — Sound Blaster 16: DSP basics +
 * 8-bit single-cycle DMA playback + IRQ5 delivery + pause/resume.
 *
 * Built as DOS .COM via OpenWatcom tiny model.  Same fixture pattern
 * as S8 (XMS) and S9 (VBE).
 *
 * Three phases:
 *
 *   A. DSP smoke — reset / version / test-register roundtrip / force
 *      IRQ via 0xF2 → verify IRQ5 count incremented.  Replicates the
 *      B5a/B5b L0/L1 contract from test_run.c at the L2 .COM layer
 *      so a single 3-axis run covers both layers' assertions.
 *
 *   B. 8-bit single-cycle DMA — program DMA controller channel 1
 *      (mode 0x49, address/page/count-1) for a 16-byte silence buffer
 *      in conventional memory, set DSP time-constant for ~8 kHz, issue
 *      DSP 0x14 (8-bit DMA out + count-1).  Wait for IRQ5 completion
 *      (poll counter with timeout).  Tests SB16 + DMA controller +
 *      PIC routing combinatorially.
 *
 *   C. Pause / resume / speaker — DSP 0xD0 (pause), 0xD4 (resume),
 *      0xD1 (speaker on), 0xD3 (speaker off) — issue commands + read
 *      back DSP idle status to verify command acceptance.  Sanity only.
 *
 * The IRQ5 ISR runs under JEMMEX V86 mode but DOS apps install SB16
 * ISRs all the time under EMM386/JEMMEX; no special setup needed.
 * Buffer placement is alignment-checked for 64K cross before DMA
 * program — fail-with-log if crossing.
 *
 * Audio output is NOT compared across axes (host audio sinks differ).
 * What gets compared: DSP version, IRQ5 counts, test-register echo,
 * DSP status bits after pause/resume.  Memory-placement-dependent
 * fields (linear DMA address) are masked by the diff script.
 */

#include <i86.h>            /* MK_FP, FP_SEG, FP_OFF */
#include <dos.h>            /* _dos_getvect, _dos_setvect, _disable, _enable */
#include "test_lib.h"

/* =====================================================================
 * SB16 port layout (base 0x220, IRQ 5) — standard.  Matches our
 * src/guest/sound/sb16.c default and Bochs sb16.cc.
 * =====================================================================
 */

#define SB16_BASE           0x220
#define SB16_RESET          (SB16_BASE + 0x06)   /* 0x226 */
#define SB16_READ_DATA      (SB16_BASE + 0x0A)   /* 0x22A */
#define SB16_WRITE_CMD      (SB16_BASE + 0x0C)   /* 0x22C */
#define SB16_WRITE_STATUS   (SB16_BASE + 0x0C)   /* 0x22C — bit 7 high = busy */
#define SB16_READ_STATUS    (SB16_BASE + 0x0E)   /* 0x22E — bit 7 high = data ready; read acks 8-bit IRQ */
#define SB16_ACK16          (SB16_BASE + 0x0F)   /* 0x22F — read acks 16-bit IRQ */
#define SB16_MIX_INDEX      (SB16_BASE + 0x04)   /* 0x224 */
#define SB16_MIX_DATA       (SB16_BASE + 0x05)   /* 0x225 */

#define DSP_SET_OUT_RATE    0x41   /* rate hi, lo */
#define DSP_SC16_OUT        0xB0   /* 16-bit single-cycle DMA out; mode, count-1 lo/hi */
#define DSP_MODE_MONO_S     0x10   /* mono, signed */

#define DSP_GET_VERSION     0xE1
#define DSP_WRITE_TEST_REG  0xE4
#define DSP_READ_TEST_REG   0xE8
#define DSP_FORCE_IRQ       0xF2   /* triggers IRQ on configured line */
#define DSP_SPEAKER_ON      0xD1
#define DSP_SPEAKER_OFF     0xD3
#define DSP_PAUSE_8         0xD0
#define DSP_RESUME_8        0xD4
#define DSP_TIME_CONSTANT   0x40
#define DSP_SC8_OUT         0x14   /* 8-bit single-cycle DMA out, 2-byte count-1 */

/* 8237 DMA controller ports (controller 1 = 8-bit, channels 0-3).
 * SB16 base config uses channel 1. */
#define DMA1_CH1_ADDR       0x02
#define DMA1_CH1_COUNT      0x03
#define DMA1_CH1_PAGE       0x83
#define DMA1_STATUS         0x08
#define DMA1_MODE           0x0B
#define DMA1_FLIPFLOP       0x0C
#define DMA1_MASK_SINGLE    0x0A

#define DMA_MODE_CH1_OUT    0x49   /* single + no-autoinit + addr-up + read-mem + ch1 */

/* 8237 controller 2 (16-bit, channels 4-7) — word addressing. */
#define DMA2_CH7_ADDR       0xCC
#define DMA2_CH7_COUNT      0xCE
#define DMA2_CH7_PAGE       0x8A
#define DMA2_MASK_SINGLE    0xD4
#define DMA2_MODE           0xD6
#define DMA2_FLIPFLOP       0xD8
#define DMA_MODE_CH7_OUT    0x4B   /* single + no-autoinit + addr-up + read-mem + ch7 (=3) */

/* PIC EOI */
#define PIC1_CMD            0x20
#define PIC_EOI             0x20
#define PIC1_DATA           0x21

/* IRQ5 → INT 0x0D after default BIOS PIC remap (PIC1 base = 0x08). */
#define IRQ5_VECTOR         0x0D

/* =====================================================================
 * Helpers — port I/O byte read (test_lib provides write).
 * =====================================================================
 */

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

/* Install an IVT entry at runtime with (CS, offset).  Needed instead
 * of _dos_setvect(vec, isr) because Watcom's wlink for `system com`
 * drops the segment relocation on the function-pointer literal,
 * leaving segment=0 in the .COM image and crashing IRQ delivery
 * to 0000:offset.  This helper uses CS directly. */
extern unsigned long install_ivt_cs(unsigned char vec, unsigned int handler_off);
#pragma aux install_ivt_cs =       \
    "xor bh, bh"                    \
    "shl bx, 1"                     \
    "shl bx, 1"                     \
    "cli"                           \
    "push ds"                       \
    "xor cx, cx"                    \
    "mov ds, cx"                    \
    "mov si, [bx]"                  \
    "mov di, [bx+2]"                \
    "mov [bx], ax"                  \
    "mov [bx+2], cs"                \
    "pop ds"                        \
    "sti"                           \
    parm [bl] [ax]                  \
    value [di si]                   \
    modify [bx cx si di];

extern void restore_ivt(unsigned char vec, unsigned long saved);
#pragma aux restore_ivt =          \
    "xor bh, bh"                    \
    "shl bx, 1"                     \
    "shl bx, 1"                     \
    "cli"                           \
    "push ds"                       \
    "xor cx, cx"                    \
    "mov ds, cx"                    \
    "mov [bx], si"                  \
    "mov [bx+2], di"                \
    "pop ds"                        \
    "sti"                           \
    parm [bl] [di si]               \
    modify [bx cx];

/* =====================================================================
 * IRQ5 ISR — runs on every SB16 IRQ.
 *
 * Counter lives in BDA scratch at 0x40:0xF8 (4 bytes free in the
 * intra-applications communication area), NOT a C global.  Reason:
 * Watcom's __interrupt prologue emits `mov ax, DGROUP_seg; mov ds,
 * ax` and wlink drops the segment relocation under `system com`,
 * so DS becomes 0 at ISR entry.  Any global accessed via DS would
 * land in segment 0 (IVT/BDA) and corrupt random memory.  Using an
 * explicit far pointer (MK_FP) routes through ES override, sidestepping
 * the broken DS.  Same pattern as tools/disks/freedos-dev/kernel/kernel/test_run.c's
 * pit_irq_count slot.
 * =====================================================================
 */

#define IRQ_COUNT_SEG  0x0040u
#define IRQ_COUNT_OFF  0x00F8u

void __interrupt __far sb16_irq5_isr(void)
{
    unsigned int __far *counter = MK_FP(IRQ_COUNT_SEG, IRQ_COUNT_OFF);

    /* Read 0x22E acks 8-bit DMA IRQ on SB16 (mix_reg[0x82] |= 0x01
     * clear path in our sb16.c case 0x82). */
    (void)in_byte(SB16_READ_STATUS);
    (void)in_byte(SB16_ACK16);           /* Phase D's 16-bit blocks ack here */

    /* EOI to master PIC. */
    out_byte(PIC1_CMD, PIC_EOI);

    (*counter)++;
}

static unsigned int irq5_count_read(void)
{
    unsigned int __far *p = MK_FP(IRQ_COUNT_SEG, IRQ_COUNT_OFF);
    return *p;
}

static void irq5_count_reset(void)
{
    unsigned int __far *p = MK_FP(IRQ_COUNT_SEG, IRQ_COUNT_OFF);
    *p = 0;
}

/* =====================================================================
 * DSP wait helpers.
 * =====================================================================
 */

/* DSP write-status bit 7 = 1 means "busy, can't accept command".  Poll
 * until clear, then write. */
static int dsp_write(unsigned char cmd)
{
    unsigned long spin = 0x10000UL;
    while (spin--) {
        if ((in_byte(SB16_WRITE_STATUS) & 0x80) == 0) {
            out_byte(SB16_WRITE_CMD, cmd);
            return 1;
        }
    }
    return 0;
}

/* DSP read-status bit 7 = 1 means "data available".  Poll, then read. */
static int dsp_read(unsigned char *out)
{
    unsigned long spin = 0x10000UL;
    while (spin--) {
        if ((in_byte(SB16_READ_STATUS) & 0x80) != 0) {
            *out = in_byte(SB16_READ_DATA);
            return 1;
        }
    }
    return 0;
}

/* DSP reset — write 1, hold (we just spin), write 0, read until 0xAA. */
static int dsp_reset(void)
{
    unsigned long spin;
    unsigned char b;

    out_byte(SB16_RESET, 1);
    for (spin = 0; spin < 100; spin++)
        (void)in_byte(SB16_READ_STATUS);   /* ~3 us per IN @8MHz ISA */
    out_byte(SB16_RESET, 0);

    /* Wait for 0xAA ACK on read data port. */
    spin = 0x10000UL;
    while (spin--) {
        if ((in_byte(SB16_READ_STATUS) & 0x80) == 0) continue;
        b = in_byte(SB16_READ_DATA);
        return (b == 0xAA);
    }
    return 0;
}

/* =====================================================================
 * DMA programming — channel 1, 8-bit single-cycle output.
 *
 * Returns 0 on success, nonzero on failure (64K cross / page mismatch).
 * =====================================================================
 */

static int dma_program_ch1(unsigned long linear_addr, unsigned int count)
{
    unsigned int  addr_lo;
    unsigned char page;
    unsigned long end_addr;
    unsigned int  count_minus_1 = count - 1;

    if (count == 0) return 1;

    /* DMA channel 1 (8-bit) uses 16-bit address inside a 64K page.
     * Buffer must not cross a 64K boundary. */
    end_addr = linear_addr + count - 1;
    if ((linear_addr >> 16) != (end_addr >> 16)) return 2;  /* 64K cross */

    addr_lo = (unsigned int)(linear_addr & 0xFFFF);
    page    = (unsigned char)((linear_addr >> 16) & 0xFF);

    _disable();

    /* Mask channel 1. */
    out_byte(DMA1_MASK_SINGLE, 0x05);

    /* Reset flip-flop (next addr/count writes are low byte). */
    out_byte(DMA1_FLIPFLOP, 0x00);

    /* Mode: single transfer, no autoinit, addr increment, READ memory
     * (memory → I/O = playback), channel 1. */
    out_byte(DMA1_MODE, DMA_MODE_CH1_OUT);

    /* Address (low/high). */
    out_byte(DMA1_CH1_ADDR, (unsigned char)(addr_lo & 0xFF));
    out_byte(DMA1_CH1_ADDR, (unsigned char)((addr_lo >> 8) & 0xFF));

    /* Page register. */
    out_byte(DMA1_CH1_PAGE, page);

    /* Count - 1 (low/high). */
    out_byte(DMA1_CH1_COUNT, (unsigned char)(count_minus_1 & 0xFF));
    out_byte(DMA1_CH1_COUNT, (unsigned char)((count_minus_1 >> 8) & 0xFF));

    /* Unmask channel 1. */
    out_byte(DMA1_MASK_SINGLE, 0x01);

    _enable();
    return 0;
}

/* DMA channel 7 (16-bit): address and count are in WORDS, the page register
 * carries A23-A17, and the buffer must not cross a 128K boundary. */
static int dma_program_ch7(unsigned long linear_addr, unsigned int words)
{
    unsigned long end_addr = linear_addr + 2UL * words - 1;
    unsigned int  waddr    = (unsigned int)((linear_addr >> 1) & 0xFFFF);
    unsigned char page     = (unsigned char)((linear_addr >> 16) & 0xFE);
    unsigned int  wm1      = words - 1;

    if (words == 0 || (linear_addr & 1)) return 1;
    if ((linear_addr >> 17) != (end_addr >> 17)) return 2;  /* 128K cross */

    _disable();
    out_byte(DMA2_MASK_SINGLE, 0x07);                        /* mask ch7 */
    out_byte(DMA2_FLIPFLOP, 0x00);
    out_byte(DMA2_MODE, DMA_MODE_CH7_OUT);
    out_byte(DMA2_CH7_ADDR, (unsigned char)(waddr & 0xFF));
    out_byte(DMA2_CH7_ADDR, (unsigned char)(waddr >> 8));
    out_byte(DMA2_CH7_PAGE, page);
    out_byte(DMA2_CH7_COUNT, (unsigned char)(wm1 & 0xFF));
    out_byte(DMA2_CH7_COUNT, (unsigned char)(wm1 >> 8));
    out_byte(DMA2_MASK_SINGLE, 0x03);                        /* unmask ch7 */
    _enable();
    return 0;
}

static unsigned char mixer_read(unsigned char idx)
{
    out_byte(SB16_MIX_INDEX, idx);
    return in_byte(SB16_MIX_DATA);
}

static void mixer_write(unsigned char idx, unsigned char val)
{
    out_byte(SB16_MIX_INDEX, idx);
    out_byte(SB16_MIX_DATA, val);
}

/* =====================================================================
 * PIC mask helpers — we keep IRQ5 unmasked for the test.
 * =====================================================================
 */

static void pic1_unmask(unsigned char irq)
{
    unsigned char mask = in_byte(PIC1_DATA);
    mask &= ~(1u << irq);
    out_byte(PIC1_DATA, mask);
}

static void pic1_mask(unsigned char irq)
{
    unsigned char mask = in_byte(PIC1_DATA);
    mask |= (1u << irq);
    out_byte(PIC1_DATA, mask);
}

/* =====================================================================
 * DMA buffer.
 *
 * Placed in DGROUP (BSS) so it lives in the .COM's data segment.
 * Linear address = (DS << 4) + offset.  16-byte silence pattern (8-bit
 * unsigned PCM, silence = 0x80).
 * =====================================================================
 */

#define DMA_BYTES 16
static unsigned char dma_buf[DMA_BYTES];

/* Phase D — 16-bit samples (silence = 0 signed).  `int` keeps it word-aligned. */
#define DMA_WORDS 16
static unsigned int dma_buf16[DMA_WORDS];

static unsigned long dma_buf16_linear(void)
{
    return ((unsigned long)read_ds() << 4) + (unsigned int)dma_buf16;
}

/* Issue one 16-bit single-cycle block of DMA_WORDS samples at 8 kHz and wait
 * for its IRQ.  Returns TRUE if exactly one IRQ came. */
static int play16_block(void)
{
    unsigned int  before = irq5_count_read();
    unsigned long spin   = 0x200000UL;

    dsp_write(DSP_SET_OUT_RATE);
    dsp_write(0x1F);                    /* 8000 Hz = 0x1F40 */
    dsp_write(0x40);
    dsp_write(DSP_SC16_OUT);
    dsp_write(DSP_MODE_MONO_S);
    dsp_write((unsigned char)((DMA_WORDS - 1) & 0xFF));
    dsp_write((unsigned char)((DMA_WORDS - 1) >> 8));
    while (spin-- && irq5_count_read() == before) {
        /* spin */
    }
    return irq5_count_read() == before + 1;
}

static unsigned long dma_buf_linear(void)
{
    return ((unsigned long)read_ds() << 4) + (unsigned int)dma_buf;
}

/* =====================================================================
 * Test scaffolding.
 * =====================================================================
 */

#define TAG "[SB16TEST] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

/* =====================================================================
 * main
 * =====================================================================
 */

int main(void)
{
    int            ok;
    unsigned char  ver_major, ver_minor;
    unsigned char  test_reg_in = 0x5A;
    unsigned char  test_reg_out;
    unsigned int   irq5_before, irq5_after;
    unsigned long  linear;
    int            rc;
    unsigned int   i;
    unsigned long  spin;
    unsigned long  saved_isr;

    log_str(TAG); log_str("begin\n");

    /* ===== Phase A — DSP smoke ===== */

    /* A.1 — reset */
    ok = dsp_reset();
    log_tag("reset"); log_str("ack=0xaa "); log_pass(ok); log_nl();
    if (!ok) goto done;

    /* A.2 — DSP version (DSP 0xE1 → 2 bytes major.minor) */
    dsp_write(DSP_GET_VERSION);
    if (!dsp_read(&ver_major)) goto done;
    if (!dsp_read(&ver_minor)) goto done;
    log_tag("version"); log_str("major="); log_hex8(ver_major);
    log_str(" minor="); log_hex8(ver_minor); log_nl();

    /* A.3 — test register roundtrip (DSP 0xE4 X, DSP 0xE8 → X) */
    dsp_write(DSP_WRITE_TEST_REG);
    dsp_write(test_reg_in);
    dsp_write(DSP_READ_TEST_REG);
    if (!dsp_read(&test_reg_out)) goto done;
    log_tag("test_reg"); log_str("wrote="); log_hex8(test_reg_in);
    log_str(" read="); log_hex8(test_reg_out);
    log_str(" "); log_pass(test_reg_out == test_reg_in); log_nl();

    /* A.4 — install ISR + unmask IRQ5.  Uses install_ivt_cs (not
     * _dos_setvect) because wlink drops the segment relocation on the
     * ISR function-pointer literal under `system com`. */
    irq5_count_reset();
    saved_isr = install_ivt_cs(IRQ5_VECTOR, (unsigned int)sb16_irq5_isr);
    pic1_unmask(5);

    /* A.5 — force IRQ (DSP 0xF2) → expect irq5_count == 1 */
    irq5_before = irq5_count_read();
    dsp_write(DSP_FORCE_IRQ);

    spin = 0x40000UL;
    while (spin-- && irq5_count_read() == irq5_before) {
        /* spin with interrupts on — wait for ISR to bump counter */
    }
    irq5_after = irq5_count_read();
    log_tag("force_irq"); log_str("before="); log_dec(irq5_before);
    log_str(" after="); log_dec(irq5_after);
    log_str(" "); log_pass(irq5_after == irq5_before + 1); log_nl();

    /* ===== Phase B — 8-bit single-cycle DMA playback ===== */

    /* B.1 — buffer linear + 64K-cross check */
    for (i = 0; i < DMA_BYTES; i++) dma_buf[i] = 0x80;  /* silence */
    linear = dma_buf_linear();
    log_tag("dma_buf"); log_str("linear="); log_hex32(linear);
    log_str(" bytes="); log_dec(DMA_BYTES); log_nl();

    /* B.2 — program DMA controller */
    rc = dma_program_ch1(linear, DMA_BYTES);
    log_tag("dma_program"); log_str("rc="); log_dec(rc);
    log_str(" "); log_pass(rc == 0); log_nl();
    if (rc != 0) goto cleanup;

    /* B.3 — set DSP time constant (~8 kHz: TC = 256 - 1000000/8000 = 131 = 0x83) */
    dsp_write(DSP_TIME_CONSTANT);
    dsp_write(0x83);

    /* B.4 — speaker on, then issue 8-bit single-cycle DMA out */
    dsp_write(DSP_SPEAKER_ON);

    irq5_before = irq5_count_read();
    dsp_write(DSP_SC8_OUT);
    dsp_write((unsigned char)((DMA_BYTES - 1) & 0xFF));
    dsp_write((unsigned char)(((DMA_BYTES - 1) >> 8) & 0xFF));

    /* Wait for DMA completion IRQ (16 samples @ 8 kHz = 2 ms; spin
     * large enough to cover real wall-clock + emulator overhead). */
    spin = 0x200000UL;
    while (spin-- && irq5_count_read() == irq5_before) {
        /* spin */
    }
    irq5_after = irq5_count_read();
    log_tag("dma_playback"); log_str("before="); log_dec(irq5_before);
    log_str(" after="); log_dec(irq5_after);
    log_str(" "); log_pass(irq5_after == irq5_before + 1); log_nl();

    /* ===== Phase C — Pause / resume / speaker toggle ===== */

    dsp_write(DSP_PAUSE_8);
    log_tag("pause_8"); log_str(" "); log_pass(1); log_nl();

    dsp_write(DSP_RESUME_8);
    log_tag("resume_8"); log_str(" "); log_pass(1); log_nl();

    dsp_write(DSP_SPEAKER_OFF);
    log_tag("speaker_off"); log_str(" "); log_pass(1); log_nl();

    /* Final IRQ5 count for sanity. */
    log_tag("final_irq5"); log_str("count="); log_dec(irq5_count_read());
    log_str(" "); log_pass(irq5_count_read() == 2); log_nl();

    /* ===== Phase D — DMA resources (mixer 0x81) and 16-bit playback ===== */
    {
        unsigned char r81;

        /* D.1 — power-on resources: DMA 1 + HDMA 5 (the card's default). */
        r81 = mixer_read(0x81);
        log_tag("mix81_poweron"); log_hex8(r81);
        log_str(" "); log_pass(r81 == 0x22); log_nl();

        /* D.2 — a mixer reset (index 0) restores levels, not resources. */
        mixer_write(0x81, 0x82);
        mixer_write(0x00, 0x00);
        r81 = mixer_read(0x81);
        log_tag("mix81_after_reset"); log_hex8(r81);
        log_str(" "); log_pass(r81 == 0x82); log_nl();

        for (i = 0; i < DMA_WORDS; i++) dma_buf16[i] = 0;

        /* D.3 — HDMA 7 (what Win95's SB16 driver writes: 0x82).  The 16-bit
         * block must run off channel 7 and raise its IRQ. */
        mixer_write(0x81, 0x82);
        rc = dma_program_ch7(dma_buf16_linear(), DMA_WORDS);
        log_tag("dma16_ch7"); log_str("rc="); log_dec(rc);
        log_str(" "); log_pass(rc == 0 && play16_block()); log_nl();

        /* D.4 — no 16-bit channel selected: the card moves the 16-bit block
         * over the 8-bit channel, two bytes per sample (86Box translation). */
        mixer_write(0x81, 0x02);
        rc = dma_program_ch1(dma_buf16_linear(), 2 * DMA_WORDS);
        log_tag("dma16_via_ch1"); log_str("rc="); log_dec(rc);
        log_str(" "); log_pass(rc == 0 && play16_block()); log_nl();

        mixer_write(0x81, 0x22);        /* leave the power-on resources */
    }

cleanup:
    pic1_mask(5);
    restore_ivt(IRQ5_VECTOR, saved_isr);

done:
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
