/*
 * tools/tests/bmdmatst.c
 *
 * OS Adapter Layer 2 scenario S20 — PIIX3 IDE Bus Master DMA (BMDMA)
 * end-to-end: PCI BAR4 discovery, PRDT setup, READ_DMA (0xC8) command,
 * BMDMA Start + Read direction, completion polling, IRQ14 dispatch,
 * MBR signature verification in the destination buffer.
 *
 * Filename `bmdmatst` is 8 chars — FAT 8.3 fit.
 *
 * Why this test is interesting:
 *   - PRDT-based DMA is a separate code path from PIO sector transfer
 *     (S14 idetest covered PIO).  Same ATA controller, same disk
 *     contents, but the data plumbing goes BMDMA engine → guest
 *     physical memory rather than through the data port.
 *   - DOS guest in V86 mode (JEMMEX loaded) needs identity-mapped
 *     conventional memory for the PRDT addresses to mean what the
 *     BMDMA engine thinks they mean.  Lower 1 MB is identity-mapped
 *     by JEMMEX, so PRDT in DGROUP BSS works (phys == linear ==
 *     seg<<4 + offset).
 *
 * 32-bit PRD-table-address write to BAR4+4 uses the same raw-opcode
 * pattern S15 pmttest established for IN EAX,DX, mirrored to OUT
 * DX,EAX.  Without it the PRD table address can't be written in one
 * shot from 16-bit code.
 *
 * Phases:
 *   A  PCI find 8086:7010 (PIIX3 IDE) → BAR4 base.  Log + PASS bit
 *      sanity-check (base > 0).
 *   B  Set up PRDT (one entry, byte_count=512, EOT flag) pointing at
 *      a 512 B DGROUP-BSS data buffer.  Compute PRDT and data-buffer
 *      physical addresses from segment:offset.
 *   C  Install IRQ14 ISR (S14 idetest pattern — BDA 0x40:0xEC counter,
 *      cascade EOI).
 *   D  ATA setup: drive 0 master, LBA 0, sector count 1.  Issue
 *      READ_DMA (0xC8) — ATA controller transitions into DMA-pending
 *      state, BMDMA Status reports Active=0 still until we kick.
 *   E  Write PRD table address (32-bit) to BAR4+0x04.
 *   F  Write BMDMA Command = 0x09 (Start | Read-direction) to
 *      BAR4+0x00 — engine kicks in, walks PRDT, copies disk sectors
 *      to guest memory, raises IRQ14 on completion.
 *   G  Poll BMDMA Status (BAR4+0x02) Active bit until clear (with
 *      timeout), then snapshot status.  Verify IRQ bit set, ACTIVE
 *      bit clear, ERROR bit clear.
 *   H  Read ATA status — verify no ERR.  Verify IRQ14 count >= 1.
 *   I  Verify MBR signature 0xAA55 at data_buf[510..511].
 *   J  Stop BMDMA (clear Start), W1C BMDMA Status IRQ + Error bits,
 *      restore IRQ14 vector.
 */

#include <i86.h>
#include "test_lib.h"

/* =====================================================================
 * Port + register constants.
 * =====================================================================
 */

#define ATA_PRI_DATA     0x1F0
#define ATA_PRI_ERR      0x1F1
#define ATA_PRI_FEATURES 0x1F1
#define ATA_PRI_SECCNT   0x1F2
#define ATA_PRI_LBA0     0x1F3
#define ATA_PRI_LBA1     0x1F4
#define ATA_PRI_LBA2     0x1F5
#define ATA_PRI_DRIVE    0x1F6
#define ATA_PRI_STATUS   0x1F7
#define ATA_PRI_COMMAND  0x1F7
#define ATA_PRI_ALT_STAT 0x3F6

#define ATA_SR_ERR   0x01
#define ATA_SR_DRQ   0x08
#define ATA_SR_BSY   0x80

#define ATA_CMD_READ_DMA  0xC8

#define ATA_DRV_LBA       0x40
#define ATA_DRV_MASTER    0x00

/* BMDMA primary-channel register offsets within BAR4. */
#define BMDMA_CMD     0x00   /* byte */
#define BMDMA_STATUS  0x02   /* byte */
#define BMDMA_PRD     0x04   /* dword */

#define BMDMA_CMD_START   0x01
#define BMDMA_CMD_READ    0x08   /* RWCON: 0=write, 1=read */
#define BMDMA_STAT_ACTIVE 0x01
#define BMDMA_STAT_ERROR  0x02
#define BMDMA_STAT_IRQ    0x04

/* PIIX3 IDE — function 1 of bus 0 device 1.  PCI BAR4 at config 0x20. */
#define PIIX3_IDE_VID    0x8086
#define PIIX3_IDE_DID    0x7010
#define PIIX3_BAR4_CFG   0x20

/* IRQ14 = master PIC base 0x08 + slave-via-cascade not — IRQ14 is on
 * slave PIC line 6 (slave base 0x70 + 6 = 0x76). */
#define IRQ14_VECTOR  0x76

#define PIC1_CMD  0x20
#define PIC2_CMD  0xA0
#define PIC_EOI   0x20

#define BDA_SEG          0x0040u
#define IRQ14_COUNT_OFF  0x00ECu   /* same slot S14 used; no coexistence */

/* =====================================================================
 * Port I/O — in_byte / in_word / pci_read16 / out_dword.
 * =====================================================================
 */

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

extern unsigned int in_word(unsigned int port);
#pragma aux in_word = "in ax, dx" parm [dx] value [ax] modify exact [ax];

/* 32-bit OUT — needed to program BMDMA PRD table address (BAR4+4) in
 * one shot.  Watcom 16-bit `unsigned long` arrives in DX:AX (DX=high,
 * AX=low).  We need EAX = (DX<<16) | AX before `OUT DX, EAX`, and the
 * port register (different name) needs to land in DX too.  Pass port
 * in BX so we don't clobber DX during the value assembly.
 *
 *   movzx eax, ax       66 0F B7 C0      ax → low 16 of EAX, upper = 0
 *   movzx edx, dx       66 0F B7 D2      val_high → low 16 of EDX
 *   shl   edx, 16       66 C1 E2 10      EDX high 16 = val_high
 *   or    eax, edx      66 09 D0         EAX = val_high<<16 | val_low
 *   mov   dx, bx        89 DA            port → DX (the OUT-instr reg)
 *   out   dx, eax       66 EF            32-bit OUT
 */
extern void out_dword(unsigned int port, unsigned long val);
#pragma aux out_dword =                                              \
    "db 66h, 0Fh, 0B7h, 0C0h"   /* movzx eax, ax */                  \
    "db 66h, 0Fh, 0B7h, 0D2h"   /* movzx edx, dx */                  \
    "db 66h, 0C1h, 0E2h, 010h"  /* shl edx, 16 */                    \
    "db 66h, 09h, 0D0h"         /* or eax, edx */                    \
    "mov dx, bx"                                                     \
    "db 66h, 0EFh"              /* out dx, eax */                    \
    parm [bx] [dx ax]                                                \
    modify [ax dx];

extern unsigned int pci_find(unsigned int vendor, unsigned int device);
#pragma aux pci_find =      \
    "xor si, si"            \
    "mov ax, 0B102h"        \
    "int 1Ah"               \
    "jc pnf"                \
    "mov ax, bx"            \
    "jmp ppd"               \
"pnf:"                       \
    "mov ax, 0FFFFh"        \
"ppd:"                       \
    parm [dx] [cx]          \
    value [ax]              \
    modify [bx cx si];

extern unsigned int pci_read16(unsigned int bdf, unsigned int reg);
#pragma aux pci_read16 =    \
    "mov ax, 0B109h"        \
    "int 1Ah"               \
    "mov ax, cx"            \
    parm [bx] [di]          \
    value [ax]              \
    modify [bx cx];

/* =====================================================================
 * IVT helpers — install_ivt_cs / restore_ivt (per
 * `[[watcom-isr-in-tiny-com]]`).
 * =====================================================================
 */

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
 * IRQ14 ISR — read ATA status (clears IRQ at controller), EOI cascade.
 * Body uses MK_FP-based __far ptr only (DS=0 prologue per
 * [[watcom-isr-in-tiny-com]]).
 * =====================================================================
 */

void __interrupt __far bmdma_irq14_isr(void)
{
    unsigned int __far *counter = MK_FP(BDA_SEG, IRQ14_COUNT_OFF);
    (void)in_byte(ATA_PRI_STATUS);
    out_byte(PIC2_CMD, PIC_EOI);
    out_byte(PIC1_CMD, PIC_EOI);
    (*counter)++;
}

static unsigned int irq14_count_read(void)
{
    unsigned int __far *p = MK_FP(BDA_SEG, IRQ14_COUNT_OFF);
    return *p;
}

static void irq14_count_reset(void)
{
    unsigned int __far *p = MK_FP(BDA_SEG, IRQ14_COUNT_OFF);
    *p = 0;
}

/* =====================================================================
 * Status polling.
 * =====================================================================
 */

static unsigned char ata_status(void)     { return in_byte(ATA_PRI_STATUS); }
static unsigned char ata_alt_status(void) { return in_byte(ATA_PRI_ALT_STAT); }

static int wait_not_busy(unsigned long spin_max)
{
    while (spin_max--) {
        if ((ata_alt_status() & ATA_SR_BSY) == 0) return 1;
    }
    return 0;
}

/* Poll BMDMA Status for IRQ bit set OR Active bit clear — either is a
 * "transfer complete" signal.  PIIX3 datasheet says Active reflects the
 * Start bit and only clears when software writes 0 to BMDMA Command;
 * real drivers (Linux, BSD) poll on IRQ instead.  Our hypervisor's
 * BMDMA also auto-clears Active on EOT for guest convenience, so this
 * predicate accepts either signal and produces the same verdict
 * cross-axis. */
static int wait_bmdma_done(unsigned int bmdma_base, unsigned long spin_max)
{
    while (spin_max--) {
        unsigned char s = in_byte(bmdma_base + BMDMA_STATUS);
        if (s & BMDMA_STAT_IRQ) return 1;
        if ((s & BMDMA_STAT_ACTIVE) == 0) return 1;
    }
    return 0;
}

/* =====================================================================
 * PRDT + data buffer (DGROUP BSS, conventional memory, V86 identity-mapped).
 *
 * Layout of one PRD entry (8 bytes):
 *    bytes 0..3 = physical address of buffer (little-endian)
 *    bytes 4..5 = byte count (low 16 — 0 means 64K per PIIX3 datasheet)
 *    bytes 6..7 = flags; bit 15 of byte 7 = EOT (end of table)
 * =====================================================================
 */

/* PRDT must be 4-byte aligned (PIIX3 datasheet — BMDMA's PRD-address
 * register masks low 2 bits).  Watcom 16-bit's default static-data
 * alignment is only 2 bytes for `unsigned long`, so we allocate an
 * oversize byte buffer and pick the first 4-byte-aligned slot inside
 * it at runtime.  GCC __attribute__((aligned)) is not supported by
 * OpenWatcom.
 *
 * prdt_storage[12] is large enough to hold a 4-byte align slack plus
 * one 8-byte PRD entry.  prdt[] below is computed in main(). */
static unsigned char prdt_storage[12];
static unsigned char data_buf[512];

/* Convert a near (DGROUP) data pointer to its linear address.  In real
 * mode or V86 with identity-mapped conventional memory, linear ==
 * physical.  Casting near→far in OpenWatcom tiny model does NOT
 * synthesize seg:off from the current DS — it just zero-fills the
 * segment, which gave us a bogus "physical" 0x377A pointing into
 * the IVT instead of into our DGROUP buffer.  Build the seg half
 * from the runtime DS via test_lib's read_ds(). */
static unsigned long near_to_linear(unsigned char *p)
{
    unsigned long seg = read_ds();
    unsigned long off = (unsigned long)(unsigned int)p;
    return (seg << 4) + off;
}

/* =====================================================================
 * Test scaffolding.
 * =====================================================================
 */

#define TAG "[BMDMATST] "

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
    unsigned long saved_isr;
    unsigned int  bdf;
    unsigned int  bmdma_base_raw, bmdma_base;
    unsigned long prdt_phys, data_phys;
    unsigned int  i;
    unsigned char ata_st, bm_st;
    unsigned int  irq_before, irq_after;

    log_str(TAG); log_str("begin\n");

    /* ===== Phase A — PCI find PIIX3 IDE + read BAR4 ===== */

    bdf = pci_find(PIIX3_IDE_VID, PIIX3_IDE_DID);
    log_tag("pci_ide"); log_str("bdf=");
    if (bdf == 0xFFFF) {
        log_str("none FAIL\n"); goto cleanup_noisr;
    }
    log_hex16(bdf);
    log_str(" "); log_pass(bdf != 0xFFFF); log_nl();

    bmdma_base_raw = pci_read16(bdf, PIIX3_BAR4_CFG);
    bmdma_base = bmdma_base_raw & 0xFFF0u;   /* mask type indicator bits */
    log_tag("bar4"); log_str("raw="); log_hex16(bmdma_base_raw);
    log_str(" base="); log_hex16(bmdma_base);
    log_str(" "); log_pass(bmdma_base != 0 && bmdma_base != 0xFFF0); log_nl();
    if (bmdma_base == 0 || bmdma_base == 0xFFF0) goto cleanup_noisr;

    /* ===== Phase B — PRDT + data buffer setup ===== */

    for (i = 0; i < sizeof(data_buf); i++) data_buf[i] = 0;
    /* Sentinel so we can tell BMDMA touched data_buf (vs zero-init). */
    data_buf[510] = 0xCC;
    data_buf[511] = 0xDD;

    data_phys = near_to_linear(data_buf);

    /* Pick the first 4-byte-aligned slot inside prdt_storage and use
     * it as the PRD entry.  Aligns prdt_phys so the BMDMA register's
     * `& ~0x3` mask doesn't shift our entry under PIIX3's heel. */
    {
        unsigned long base = near_to_linear(prdt_storage);
        unsigned long aligned = (base + 3UL) & ~3UL;
        unsigned int  pad = (unsigned int)(aligned - base);
        unsigned char *p = prdt_storage + pad;
        /* Little-endian store of phys_addr (data_phys) at PRD bytes 0..3 */
        p[0] = (unsigned char)(data_phys & 0xFF);
        p[1] = (unsigned char)((data_phys >>  8) & 0xFF);
        p[2] = (unsigned char)((data_phys >> 16) & 0xFF);
        p[3] = (unsigned char)((data_phys >> 24) & 0xFF);
        /* byte_count low word at bytes 4..5 = 512 (0x0200 little-endian) */
        p[4] = 0x00;
        p[5] = 0x02;
        /* flags+reserved high word at bytes 6..7; bit 15 of byte 7 = EOT */
        p[6] = 0x00;
        p[7] = 0x80;
        prdt_phys = aligned;
    }

    log_tag("ds"); log_hex16(read_ds()); log_nl();
    log_tag("prdt_phys"); log_hex32(prdt_phys); log_nl();
    log_tag("data_phys"); log_hex32(data_phys); log_nl();

    /* ===== Phase C — IRQ14 ISR install ===== */

    irq14_count_reset();
    saved_isr = install_ivt_cs(IRQ14_VECTOR, (unsigned int)bmdma_irq14_isr);

    /* ===== Phase D — ATA setup + READ_DMA ===== */

    if (!wait_not_busy(0x40000UL)) {
        log_tag("init_busy"); log_str(" FAIL\n"); goto cleanup;
    }

    out_byte(ATA_PRI_DRIVE, ATA_DRV_LBA | ATA_DRV_MASTER);
    for (i = 0; i < 4; i++) (void)ata_alt_status();
    if (!wait_not_busy(0x40000UL)) {
        log_tag("select_busy"); log_str(" FAIL\n"); goto cleanup;
    }

    out_byte(ATA_PRI_SECCNT, 1);
    out_byte(ATA_PRI_LBA0,   0);
    out_byte(ATA_PRI_LBA1,   0);
    out_byte(ATA_PRI_LBA2,   0);

    /* Pre-clear any stale BMDMA status. */
    out_byte(bmdma_base + BMDMA_STATUS,
             BMDMA_STAT_ERROR | BMDMA_STAT_IRQ);

    irq_before = irq14_count_read();
    out_byte(ATA_PRI_COMMAND, ATA_CMD_READ_DMA);

    /* ===== Phase E — write PRD table address ===== */

    out_dword(bmdma_base + BMDMA_PRD, prdt_phys);

    /* ===== Phase F — kick BMDMA: Start + Read direction ===== */

    out_byte(bmdma_base + BMDMA_CMD,
             BMDMA_CMD_START | BMDMA_CMD_READ);

    /* ===== Phase G — wait completion ===== */

    if (!wait_bmdma_done(bmdma_base, 0x400000UL)) {
        log_tag("bmdma_done_timeout");
        log_str(" status="); log_hex8(in_byte(bmdma_base + BMDMA_STATUS));
        log_str(" FAIL\n");
        goto cleanup;
    }

    /* Don't write BMDMA_CMD = 0 here — clearing Start mid-transfer on
     * our hypervisor's impl makes the AP-side's while-loop check
     * `b->command & SSBM` fall false and abort early (data already
     * written for the part completed, but the post-loop mfence /
     * status-update sequence interleaves with the BSP's clear in a
     * way that left data_buf reading the sentinel back).  Per the
     * standard PIIX3 driver protocol Cmd=0 should be the LAST step,
     * after status snapshot + IRQ ack — we follow that order here.
     *
     * We snapshot status while Active may still be set on
     * spec-conformant emulators (Bochs, QEMU); the PASS gate checks
     * IRQ bit + Error bit, NOT Active (which is axis-dependent at
     * this moment). */
    irq_after = irq14_count_read();
    bm_st = in_byte(bmdma_base + BMDMA_STATUS);
    ata_st = ata_status();

    log_tag("bmdma_status"); log_str("post=");
    log_hex8(bm_st);
    log_str(" active="); log_dec((bm_st & BMDMA_STAT_ACTIVE) != 0);
    log_str(" irq=");    log_dec((bm_st & BMDMA_STAT_IRQ) != 0);
    log_str(" err=");    log_dec((bm_st & BMDMA_STAT_ERROR) != 0);
    log_str(" ");
    log_pass((bm_st & BMDMA_STAT_IRQ) != 0 &&
             (bm_st & BMDMA_STAT_ERROR) == 0);
    log_nl();

    /* ===== Phase H — ATA status + IRQ14 count ===== */

    log_tag("ata_status_post"); log_hex8(ata_st);
    log_str(" "); log_pass((ata_st & ATA_SR_ERR) == 0); log_nl();

    log_tag("irq14_delta"); log_dec(irq_after - irq_before);
    log_str(" "); log_pass((irq_after - irq_before) >= 1); log_nl();

    /* ===== Phase I — verify MBR signature in destination buffer ===== */

    log_tag("data_buf_head"); log_str("b0=");
    log_hex8(data_buf[0]); log_str(" b1="); log_hex8(data_buf[1]);
    log_str(" b2="); log_hex8(data_buf[2]); log_str(" b3="); log_hex8(data_buf[3]);
    log_nl();

    {
        unsigned int sig = (unsigned int)data_buf[510]
                         | ((unsigned int)data_buf[511] << 8);
        log_tag("mbr_signature"); log_str("word=");
        log_hex16(sig);
        log_str(" "); log_pass(sig == 0xAA55); log_nl();
    }

    /* ===== Phase J — cleanup =====
     * Clear Start; W1C IRQ + Error bits so the next driver/test
     * sees a clean BMDMA channel.  Done LAST per PIIX3 protocol —
     * not mid-transfer where our hypervisor's AP loop reads the
     * Start bit. */
    out_byte(bmdma_base + BMDMA_CMD, 0);
    out_byte(bmdma_base + BMDMA_STATUS,
             BMDMA_STAT_ERROR | BMDMA_STAT_IRQ);

cleanup:
    restore_ivt(IRQ14_VECTOR, saved_isr);

cleanup_noisr:
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
