/*
 * virgerb_tab.h — S3 ViRGE/DX (86C375, PCI 5333:8A01) register READBACK judging table.
 *
 * JUDGE = THE SPEC, never an emulator (86Box/QEMU/our VMM are *subjects*, not oracles):
 *   - S3 DB019-B "ViRGE Integrated 3D Accelerator" (1996-08, original 86C325)
 *       docs/ref/datasheets/S3-DB019-B-ViRGE-1996-08.txt
 *   - AS AMENDED BY the ViRGE/DX & GX delta book (Preliminary 1997-04)
 *       docs/ref/datasheets/S3-ViRGE-DX-GX-1997-04-delta.txt
 *     Where the two differ the delta wins (delta §1.10: it describes how DX/GX
 *     differ; everything it does not mention stays as DB019-B says).
 *   Index of registers: docs/device/CONFORMANCE-VIRGE-DX.md (parts A/B/C/DX; DX §2
 *   lists verdict corrections).  Bit semantics below were taken from the spec text.
 *
 * specline: line number in the DB019-B txt of the register's BODY description
 *   (chapter 16-25 header line, not the Appendix-B table), or (delta line + 50000)
 *   when the delta book defines the register (new register) or overrides the
 *   bits this row judges.  Both books' lines are also cited in each row comment.
 *
 * WHAT IS JUDGED
 *   rw       bits the spec defines as R/W: the written value must read back.
 *   ro_mask/ro_val  bits whose read value the SPEC FIXES (hardwired IDs, "=0"/"=1"
 *            bits of read-only registers, PCI "returns 0", hardwired DEVSEL...).
 * WHAT IS NOT JUDGED (in neither mask)
 *   - power-on defaults (the VBIOS POST rewrites them before DOS runs);
 *   - reserved bits: 'R' = "write 0, read undefined" (DB 7492, 9559, 10155, 11756,
 *     14433, 15239, 15528, 15791, 16021, 16738), and "Reserved = 0" bits of R/W
 *     registers (write-0 obligation; the read value is not stated);
 *   - field bits the spec says "must be 0" / "must be 000b" / "must be quadword
 *     aligned" (sign bits of S3d start values, stride/base LSBs): only 0 may be
 *     written, so a pattern write would leave the spec;
 *   - runtime status (retrace, FIFO slots, engine idle, IRQ status, W1C bits,
 *     auto-cleared bits, LPB FIFO/pointer status) — behaviour, not readback;
 *   - cross-register relations (MM8504[31:24]==MM8508[31:24], PCI 2Ch == CR81-84,
 *     MMFF20 b12 mirrors b4, CR4A/4B stack) — the driver may check them separately;
 *   - bits whose meaning the two books contradict (excluded per bit, row comment
 *     cites both lines); a whole register that is contradictory gets F_SILENT.
 *   - "safety" exclusions: some spec R/W bits are deliberately left out of rw
 *     because writing a pattern into them can stop a clock, change memory timing,
 *     cut PIO/I/O decode or raise an IRQ (MISC clock select, CR32 b4, CR37 b0/b3,
 *     CR68 b3-0, CR6F b4-3/b0, SR1A b4-0, SRB b0).  The row comment says so.
 *
 * DRIVER CONTRACT (what a row means operationally)
 *   normal row : orig = read; write (orig & ~rw) | (pat & rw) for a few patterns;
 *                expect (rd & rw) == (pat & rw) and (rd & ro_mask) == ro_val;
 *                finally write orig back.  Bits outside rw are always written with
 *                their original value (that is what makes the safety exclusions safe).
 *   F_NOWRITE  : never write; read once and check ro_mask/ro_val only.  rw is still
 *                filled with the spec's R/W bits for documentation.
 *   F_WO       : write-only, no readback defined — coverage row, nothing judged.
 *   F_SILENT   : spec silent/contradictory on readback — report value, do not judge.
 *   F_RPORT    : write port = idx, read port = rport.
 *   F_UNLOCK   : CR38=48h, CR39=A5h, SR08=06h first.  CR39=A5h is also what makes
 *                CR36/CR37/CR68/CR6F writable (DB 10483, 10528, 11520, 11690).
 * PREREQUISITES the driver owns (not encoded per row)
 *   CR11 b7=0 and CR35 b5-4=0 before CR0-CR7/CR9/CR10/CR11/CR15/CR16/CR17 rows
 *   (DB 8435-8439, 10438-10465); CR33 b4=0 (RAMDAC) and b6=0 (AR0-F/AR11) and PAS
 *   handling for AR rows (DB 9125-9126); CR40 b0=1 before any S3d MMIO row (DB 18032-
 *   18033; CR40 itself is F_NOWRITE); MMIO through the old (Trio64-type) window,
 *   CR53 b4-3=10 (DB 11042-11048): A8000-AFFFF carries MMIO offsets 8000h-FFFFh
 *   (offsets per Table 15-1, 5812-5833), so offset A4D4h is at A000:A4D4.  Reading 3?A
 *   resets the attribute flip-flop (DB 9096-9097); reading CR45 resets the cursor
 *   colour stack pointer (DB 10881-10884).
 *
 * Aliases: S3d A4xx/A8xx/ACxx (2D) and B0xx/B4xx (3D) with the same mnemonic are one
 *   register at several addresses (DB 11760-11765); only the A4xx/B4xx view plus the
 *   line/polygon/3D-line-only registers are listed.  LPB FF44-FF5C alias FF40.
 */
#ifndef VIRGERB_TAB_H
#define VIRGERB_TAB_H

/* sp */
#define SP_PORT 0   /* direct I/O port, idx = port (e.g. 0x3C2 write / 0x3CC read handled via F_RPORT) */
#define SP_SR   1   /* 3C4/3C5 index idx */
#define SP_CR   2   /* 3D4/3D5 index idx (colour I/O base) */
#define SP_GR   3   /* 3CE/3CF */
#define SP_AR   4   /* 3C0/3C1 attribute controller, idx = index (driver handles flip-flop & PAS) */
#define SP_MMIO 5   /* MMIO offset 0x8000-0xFFFF, reached through the old-MMIO window A000:off (CR53 bit 4); width 32 */
#define SP_PCI  6   /* PCI config of the VGA function, idx = config offset, width 8/16/32 */
/* flags */
#define F_NOWRITE 0x01  /* writing has a side effect / starts something / is write-only-trigger: only read & check ro bits */
#define F_WO      0x02  /* write-only: no readback defined — row exists for coverage, nothing judged */
#define F_RPORT   0x04  /* read port differs from write port: rport = read port (MISC 3C2->3CC, Feature 3DA->3CA etc.) */
#define F_SILENT  0x08  /* spec silent/contradictory on readback: report but do not judge */
#define F_UNLOCK  0x10  /* needs the S3 extension unlock (CR38=48h, CR39=A5h, SR08=06h) — set for all extension regs */
typedef struct {
    unsigned char  sp;
    unsigned char  width;      /* 8, 16 or 32 bits */
    unsigned int   idx;        /* port / index / MMIO offset / PCI offset */
    unsigned int   rport;      /* only with F_RPORT */
    unsigned long  rw;         /* bits that must read back exactly what was written */
    unsigned long  ro_mask;    /* bits whose read value is FIXED by the spec regardless of writes (hardwired IDs, read-as-0/1 bits) */
    unsigned long  ro_val;     /* their fixed value */
    unsigned char  flags;
    const char    *name;       /* short, e.g. "CR58" or "MM8190" */
    unsigned int   specline;   /* line in the spec txt that defines it (DB019-B), or delta line + 50000 when the delta defines/overrides it */
} rbent_t;

#define FU F_UNLOCK

static const rbent_t virgerb_tab[] = {
/* ===== A §1 General registers (MISC / Feature / Input Status / 3C3) ===== */
{SP_PORT, 8, 0x3C2, 0x3CC, 0xE3UL, 0, 0, F_RPORT, "MISC", 7506},     /* A§1, spec 7506-7556 — b3-2 DCLK select left out (safety: may stop/retune DCLK, 9801-9806); b4 "Reserved = 0" */
{SP_PORT, 8, 0x3DA, 0x3CA, 0x08UL, 0, 0, F_RPORT, "FCR", 7560},      /* A§1, spec 7560-7577 — only b3 VSSL defined; b2-0/b7-4 "Reserved = 0" (W/R pair, read value unstated) */
{SP_PORT, 8, 0x3C2, 0, 0, 0x6FUL, 0x00UL, F_NOWRITE, "ISR0", 7588},   /* A§1, spec 7595-7604 — read-only; b3-0,b6-5 "=0"; b4 SENSE, b7 VINT pending are runtime; write = MISC */
{SP_PORT, 8, 0x3DA, 0, 0, 0xC6UL, 0x04UL, F_NOWRITE, "ISR1", 7616},   /* A§1, spec 7623-7639 — b1 "=0", b2 "Reserved = 1", b7-6 "=0"; b0/b3/b5-4 runtime; write = FCR; read resets AFF */
{SP_PORT, 8, 0x3C3, 0, 0x01UL, 0, 0, 0, "3C3", 7657},                /* A§1, spec 7657-7671, delta 2941-2956 — b0 VGA enable (ORed with MM8510_0 on DX); b7-1 R */

/* ===== A §2 Sequencer SR0-SR4 ===== */
{SP_PORT, 8, 0x3C4, 0, 0x1FUL, 0, 0, 0, "SRX", 7690},                /* A§2, spec 7698-7705 — b4-0 index; b7-5 R */
{SP_SR, 8, 0x00, 0, 0x03UL, 0, 0, F_NOWRITE, "SR0", 7732},            /* A§2, spec 7737-7748 — reset bits ("no function for ViRGE") but F_NOWRITE by policy; b7-2 "=0" */
{SP_SR, 8, 0x01, 0, 0x3DUL, 0, 0, 0, "SR1", 7754},                   /* A§2, spec 7761-7796, delta 2150 — b1 "Reserved = 0", b7-6 "=0"; b5 screen off may lag 3 HSYNC (DX) */
{SP_SR, 8, 0x02, 0, 0x0FUL, 0, 0, 0, "SR2", 7802},                   /* A§2, spec 7809-7817 — b7-4 "Reserved = 0" */
{SP_SR, 8, 0x03, 0, 0x3FUL, 0, 0, 0, "SR3", 7828},                   /* A§2, spec 7833-7860 — b7-6 "=0" */
{SP_SR, 8, 0x04, 0, 0x0EUL, 0, 0, 0, "SR4", 7873},                   /* A§2, spec 7880-7908 — b0 "Reserved = 0", b7-4 "=0" */

/* ===== A §6/§7/§10 Extended sequencer SR08-SR1C ===== */
{SP_SR, 8, 0x08, 0, 0x0FUL, 0, 0, F_NOWRITE|FU, "SR08", 9566},       /* A§6, spec 9566-9575 — unlock key (xxxx0110); lock tested separately by driver */
{SP_SR, 8, 0x09, 0, 0x80UL, 0, 0, F_NOWRITE|FU, "SR09", 9579},       /* A§7, spec 9581-9604 — b7=1 makes extended regs MMIO-only: PIO restore could be lost */
{SP_SR, 8, 0x0A, 0, 0xE0UL, 0, 0, F_NOWRITE|FU, "SR0A", 9608},       /* A§10, spec 9610-9638 — b6 RAS1 (4MB needs 1), b5 PD tri-state, b7 2-MCLK writes: memory interface */
{SP_SR, 8, 0x0B, 0, 0xF2UL, 0, 0, FU, "SR0B", 9649},                 /* A§10, spec 9651-9688 — b0 "dot clock = VCLKI" left out (safety: stops DCLK); b3-2 R */
{SP_SR, 8, 0x0D, 0, 0xF1UL, 0, 0, FU, "SR0D", 9690},                 /* A§10, spec 9692-9742, delta 2154 — b1 reserved on DX (VAFC gone); b3-2 R */
{SP_SR, 8, 0x10, 0, 0x7FUL, 0, 0, F_NOWRITE|FU, "SR10", 9743},       /* A§10, spec 9745-9766 — MCLK N/R: random MCLK can corrupt VRAM; b7 R */
{SP_SR, 8, 0x11, 0, 0x7FUL, 0, 0, F_NOWRITE|FU, "SR11", 9768},       /* A§10, spec 9770-9785 — MCLK M; b7 R */
{SP_SR, 8, 0x12, 0, 0xFFUL, 0, 0, F_NOWRITE|FU, "SR12", 52155},      /* A§10/DX D16, spec 9796-9822, delta 2155-2156 — DCLK N + 3-bit R (b7 added by DX); PLL load (SR15_1) */
{SP_SR, 8, 0x13, 0, 0x7FUL, 0, 0, F_NOWRITE|FU, "SR13", 9824},       /* A§10, spec 9826-9844 — DCLK M; b7 R; PLL load */
{SP_SR, 8, 0x14, 0, 0xFFUL, 0, 0, F_NOWRITE|FU, "SR14", 9855},       /* A§10, spec 9857-9918 — PLL power-down, external MCLK/DCLK select */
{SP_SR, 8, 0x15, 0, 0xFFUL, 0, 0, F_NOWRITE|FU, "SR15", 9922},       /* A§10, spec 9924-10000 — b0/b1/b5 PLL load triggers, b5 "must never be left set" */
{SP_SR, 8, 0x16, 0, 0, 0, 0, F_SILENT|FU, "SR16", 10004},            /* A§10, spec 10006-10015 — "Read/Write", but a read is the clock-test count (§9.4 3705-3727; virgeres clk_*) and what a write stores is unstated */
{SP_SR, 8, 0x17, 0, 0, 0, 0, F_SILENT|FU, "SR17", 10026},            /* A§10, spec 10028 "Read Only" vs table 17689-17690 "R/W" — contradictory */
{SP_SR, 8, 0x18, 0, 0xFFUL, 0, 0, FU, "SR18", 10041},                /* A§9, spec 10043-10100 — DAC signature/power-down/clock-x2: display-only effects */
{SP_SR, 8, 0x1A, 0, 0x20UL, 0, 0, FU, "SR1A", 52443},                /* DX D19/D20, delta 2443-2476 — only b5 pedestal judged; b4 FCTD ("BIOS must set 1") and b3-0 PLL adjust left out (safety); b7-6 R */
{SP_SR, 8, 0x1B, 0, 0x07UL, 0, 0, FU, "SR1B", 52487},                /* DX D21, delta 2487-2502 — b2-0 DAC output current; b7-3 R */
{SP_SR, 8, 0x1C, 0, 0x03UL, 0, 0, FU, "SR1C", 10104},                /* A§10, spec 10106-10125, delta 2157 — b1-0 SIGSEL (PCI meanings); table 17702 lists b1 twice */

/* ===== A §3 CRTC standard CR0-CR18 (+ CR22/CR24) ===== */
{SP_PORT, 8, 0x3D4, 0, 0xFFUL, 0, 0, 0, "CRX", 7931},                /* A§3, spec 7941-7946 — 8-bit index (DX §2.1: CR80-93 exist) */
{SP_CR, 8, 0x00, 0, 0xFFUL, 0, 0, 0, "CR00", 7974},                  /* A§3, spec 7976-7989 */
{SP_CR, 8, 0x01, 0, 0xFFUL, 0, 0, 0, "CR01", 7993},                  /* A§3, spec 7995-8007 */
{SP_CR, 8, 0x02, 0, 0xFFUL, 0, 0, 0, "CR02", 8018},                  /* A§3, spec 8020-8032 */
{SP_CR, 8, 0x03, 0, 0x7FUL, 0, 0, 0, "CR03", 8036},                  /* A§3, spec 8043-8066 — b7 R */
{SP_CR, 8, 0x04, 0, 0xFFUL, 0, 0, 0, "CR04", 8078},                  /* A§3, spec 8080-8092 */
{SP_CR, 8, 0x05, 0, 0xFFUL, 0, 0, 0, "CR05", 8096},                  /* A§3, spec 8104-8129 */
{SP_CR, 8, 0x06, 0, 0xFFUL, 0, 0, 0, "CR06", 8138},                  /* A§3, spec 8140-8153 */
{SP_CR, 8, 0x07, 0, 0xFFUL, 0, 0, 0, "CR07", 8157},                  /* A§3, spec 8162-8182 */
{SP_CR, 8, 0x08, 0, 0x7FUL, 0, 0, 0, "CR08", 8193},                  /* A§3, spec 8200-8211 — b7 "=0" */
{SP_CR, 8, 0x09, 0, 0xFFUL, 0, 0, 0, "CR09", 8217},                  /* A§3, spec 8225-8243 */
{SP_CR, 8, 0x0A, 0, 0x3FUL, 0, 0, 0, "CR0A", 8253},                  /* A§3, spec 8260-8268 — b7-6 "=0" */
{SP_CR, 8, 0x0B, 0, 0x7FUL, 0, 0, 0, "CR0B", 8278},                  /* A§3, spec 8285-8302 — b7 "=0" */
{SP_CR, 8, 0x0C, 0, 0xFFUL, 0, 0, 0, "CR0C", 8313},                  /* A§3, spec 8315-8322 */
{SP_CR, 8, 0x0D, 0, 0xFFUL, 0, 0, 0, "CR0D", 8326},                  /* A§3, spec 8328-8334 */
{SP_CR, 8, 0x0E, 0, 0xFFUL, 0, 0, 0, "CR0E", 8338},                  /* A§3, spec 8340-8347 (table 17437 "HW cursor colour" contradicted by CR4A/4B 10870) */
{SP_CR, 8, 0x0F, 0, 0xFFUL, 0, 0, 0, "CR0F", 8351},                  /* A§3, spec 8353-8359 */
{SP_CR, 8, 0x10, 0, 0xFFUL, 0, 0, 0, "CR10", 8370},                  /* A§3, spec 8372-8381 */
{SP_CR, 8, 0x11, 0, 0xFFUL, 0, 0, 0, "CR11", 8385},                  /* A§3, spec 8392-8439 — b4/b5 IRQ ff controls harmless while CR32_4=0; b7 locks CR0-7 (restored) */
{SP_CR, 8, 0x12, 0, 0xFFUL, 0, 0, 0, "CR12", 8443},                  /* A§3, spec 8445-8457 */
{SP_CR, 8, 0x13, 0, 0xFFUL, 0, 0, 0, "CR13", 8468},                  /* A§3, spec 8470-8487 */
{SP_CR, 8, 0x14, 0, 0x7FUL, 0, 0, 0, "CR14", 8491},                  /* A§3, spec 8499-8515 — b7 "=0" */
{SP_CR, 8, 0x15, 0, 0xFFUL, 0, 0, 0, "CR15", 8528},                  /* A§3, spec 8530-8542 */
{SP_CR, 8, 0x16, 0, 0xFFUL, 0, 0, 0, "CR16", 8546},                  /* A§3, spec 8548-8562 — full 8 bits (8557-8562) */
{SP_CR, 8, 0x17, 0, 0xEFUL, 0, 0, 0, "CR17", 8573},                  /* A§3, spec 8580-8646 — b4 "=0" */
{SP_CR, 8, 0x18, 0, 0xFFUL, 0, 0, 0, "CR18", 8650},                  /* A§3, spec 8652-8667 */
{SP_CR, 8, 0x22, 0, 0, 0, 0, 0, "CR22", 8678},                       /* A§3, spec 8680-8690 — read-only CPU latch (runtime value) */
{SP_CR, 8, 0x24, 0, 0, 0x40UL, 0x00UL, 0, "CR24", 8694},             /* A§3, spec 8702-8711 — read-only; b6 "=0"; b4-0 index, b5 ENV, b7 AFF runtime (table 17491 "5-0") */

/* ===== A §4 Graphics controller GR0-GR8 ===== */
{SP_PORT, 8, 0x3CE, 0, 0x0FUL, 0, 0, 0, "GRX", 8735},                /* A§4, spec 8743-8750 — b7-4 "Reserved = 0" */
{SP_GR, 8, 0x00, 0, 0x0FUL, 0, 0, 0, "GR0", 8778},                   /* A§4, spec 8786-8793 — b7-4 "=0" */
{SP_GR, 8, 0x01, 0, 0x0FUL, 0, 0, 0, "GR1", 8799},                   /* A§4, spec 8806-8815 */
{SP_GR, 8, 0x02, 0, 0x0FUL, 0, 0, 0, "GR2", 8826},                   /* A§4, spec 8835-8842 */
{SP_GR, 8, 0x03, 0, 0x1FUL, 0, 0, 0, "GR3", 8848},                   /* A§4, spec 8856-8886 — b7-5 "=0" */
{SP_GR, 8, 0x04, 0, 0x03UL, 0, 0, 0, "GR4", 8890},                   /* A§4, spec 8895-8910 — b7-2 "=0" */
{SP_GR, 8, 0x05, 0, 0x7BUL, 0, 0, 0, "GR5", 8921},                   /* A§4, spec 8926-8994 — b2 and b7 "=0" */
{SP_GR, 8, 0x06, 0, 0x0FUL, 0, 0, 0, "GR6", 9000},                   /* A§4, spec 9007-9038 — b7-4 "=0" */
{SP_GR, 8, 0x07, 0, 0x0FUL, 0, 0, 0, "GR7", 9044},                   /* A§4, spec 9052-9062 */
{SP_GR, 8, 0x08, 0, 0xFFUL, 0, 0, 0, "GR8", 9066},                   /* A§4, spec 9076-9083 */

/* ===== A §5 Attribute controller AR0-AR14, RAMDAC ===== */
{SP_PORT, 8, 0x3C0, 0, 0x3FUL, 0, 0, F_NOWRITE, "ARX", 9105},        /* A§5, spec 9113-9128, 9100 — index read at 3C0; flip-flop/PAS owned by driver */
{SP_AR, 8, 0x00, 0, 0x3FUL, 0, 0, 0, "AR00", 9158},                  /* A§5, spec 9166-9173 — b7-6 "=0" */
{SP_AR, 8, 0x01, 0, 0x3FUL, 0, 0, 0, "AR01", 9158},                  /* A§5, spec 9158 */
{SP_AR, 8, 0x02, 0, 0x3FUL, 0, 0, 0, "AR02", 9158},                  /* A§5, spec 9158 */
{SP_AR, 8, 0x03, 0, 0x3FUL, 0, 0, 0, "AR03", 9158},                  /* A§5, spec 9158 */
{SP_AR, 8, 0x04, 0, 0x3FUL, 0, 0, 0, "AR04", 9158},                  /* A§5, spec 9158 */
{SP_AR, 8, 0x05, 0, 0x3FUL, 0, 0, 0, "AR05", 9158},                  /* A§5, spec 9158 */
{SP_AR, 8, 0x06, 0, 0x3FUL, 0, 0, 0, "AR06", 9158},                  /* A§5, spec 9158 */
{SP_AR, 8, 0x07, 0, 0x3FUL, 0, 0, 0, "AR07", 9158},                  /* A§5, spec 9158 */
{SP_AR, 8, 0x08, 0, 0x3FUL, 0, 0, 0, "AR08", 9158},                  /* A§5, spec 9158 */
{SP_AR, 8, 0x09, 0, 0x3FUL, 0, 0, 0, "AR09", 9158},                  /* A§5, spec 9158 */
{SP_AR, 8, 0x0A, 0, 0x3FUL, 0, 0, 0, "AR0A", 9158},                  /* A§5, spec 9158 */
{SP_AR, 8, 0x0B, 0, 0x3FUL, 0, 0, 0, "AR0B", 9158},                  /* A§5, spec 9158 */
{SP_AR, 8, 0x0C, 0, 0x3FUL, 0, 0, 0, "AR0C", 9158},                  /* A§5, spec 9158 */
{SP_AR, 8, 0x0D, 0, 0x3FUL, 0, 0, 0, "AR0D", 9158},                  /* A§5, spec 9158 */
{SP_AR, 8, 0x0E, 0, 0x3FUL, 0, 0, 0, "AR0E", 9158},                  /* A§5, spec 9158 */
{SP_AR, 8, 0x0F, 0, 0x3FUL, 0, 0, 0, "AR0F", 9158},                  /* A§5, spec 9158 */
{SP_AR, 8, 0x10, 0, 0xEFUL, 0, 0, 0, "AR10", 9186},                  /* A§5, spec 9193-9255 — b4 "=0" */
{SP_AR, 8, 0x11, 0, 0xFFUL, 0, 0, 0, "AR11", 9259},                  /* A§5, spec 9264-9271 — full 8-bit border colour */
{SP_AR, 8, 0x12, 0, 0x3FUL, 0, 0, 0, "AR12", 9275},                  /* A§5, spec 9283-9310 — b7-6 "=0" */
{SP_AR, 8, 0x13, 0, 0x0FUL, 0, 0, 0, "AR13", 9316},                  /* A§5, spec 9325-9347 — b7-4 "=0" */
{SP_AR, 8, 0x14, 0, 0x0FUL, 0, 0, 0, "AR14", 9360},                  /* A§5, spec 9368-9380 — b7-4 "=0" */
{SP_PORT, 8, 0x3C6, 0, 0xFFUL, 0, 0, 0, "DACMSK", 9399},             /* A§5, spec 9401-9414 */
{SP_PORT, 8, 0x3C7, 0, 0, 0xFCUL, 0x00UL, F_NOWRITE, "DACST", 9458}, /* A§5, spec 9460-9474 — read-only status; b7-2 "=0"; b1-0 runtime; write = DAC read index */
{SP_PORT, 8, 0x3C8, 0, 0xFFUL, 0, 0, F_NOWRITE, "DACWX", 9480},      /* A§5, spec 9482-9519 — write starts a palette write sequence; read may be GIP data */
/* 3C9 DAC data excluded: 3-byte read/write protocol advances the index (spec 9523-9545) — dedicated DAC test */

/* ===== A §6 Chip ID / locks / compatibility, DX new CRs ===== */
{SP_CR, 8, 0x23, 0, 0, 0, 0, FU, "CR23", 52506},                     /* DX D27, delta 2506-2518 — all bits R (must be 00H before CR26) */
{SP_CR, 8, 0x26, 0, 0, 0, 0, F_SILENT|F_NOWRITE|FU, "CR26", 52522},  /* DX D28, delta 2524 "Read Only" vs 2527-2529 "must write 00H" vs DB 8696 (alias of CR24) */
{SP_CR, 8, 0x2D, 0, 0, 0xFFUL, 0x8AUL, FU, "CR2D", 52158},           /* A§6/DX D1, spec 10159-10170, delta 2158 — Device ID high = 8AH (DB 56H superseded) */
{SP_CR, 8, 0x2E, 0, 0, 0xFFUL, 0x01UL, FU, "CR2E", 52159},           /* A§6/DX D1, spec 10174-10183, delta 2159 — Device ID low = 01H */
{SP_CR, 8, 0x2F, 0, 0, 0, 0, FU, "CR2F", 52160},                     /* A§6/DX D3, spec 10194-10205, delta 2160 — read-only, "xxH varies with stepping" */
{SP_CR, 8, 0x30, 0, 0, 0, 0, F_SILENT|FU, "CR30", 10209},            /* A§6, spec 10211-10220 "E1H" vs table 17726 "Chip ID - EH"; delta silent; read-only */
{SP_CR, 8, 0x31, 0, 0x7DUL, 0, 0, FU, "CR31", 10224},                /* A§7, spec 10229-10284 — b1,b7 R */
{SP_CR, 8, 0x32, 0, 0x40UL, 0, 0, FU, "CR32", 10287},                /* A§6, spec 10292-10321 — b4 INT EN left out (safety: stray IRQ); b7,b5,b3-0 R */
{SP_CR, 8, 0x33, 0, 0x7AUL, 0, 0, FU, "CR33", 10327},                /* A§6, spec 10332-10361 — b0,b2,b7 R (b2 read value unstated) */
{SP_CR, 8, 0x34, 0, 0x17UL, 0, 0, FU, "CR34", 10373},                /* A§6, spec 10378-10404 — b3,b7-5 R */
{SP_CR, 8, 0x35, 0, 0x3FUL, 0, 0, FU, "CR35", 10417},                /* A§6/§7, spec 10422-10465 — b7-6 R; b5-4 lock timing regs (restored) */
{SP_CR, 8, 0x36, 0, 0xECUL, 0x03UL, 0x02UL, F_NOWRITE|FU, "CR36", 52161}, /* A§6/DX D4-D7, spec 10478-10512, delta 2161-2167 — b1-0 read-only, hardwired PCI (=10b, DB 10492-10496); b7-5/b3-2 memory size/type: not written */
{SP_CR, 8, 0x37, 0, 0x04UL, 0, 0, FU, "CR37", 52168},                /* A§6/DX D8-D9, spec 10523-10555, delta 2168-2174 — only b2 subsystem-ID source; b0 (I/O access AND PCI04_0) and b3 (internal clocks) left out (safety); b7-5 R (10534) vs "for BIOS" (17787); b4 reserved DX */
{SP_CR, 8, 0x38, 0, 0xFFUL, 0, 0, F_NOWRITE|FU, "CR38", 10566},      /* A§6, spec 10568-10575 — lock key 01xx10xx; lock tested separately */
{SP_CR, 8, 0x39, 0, 0xFFUL, 0, 0, F_NOWRITE|FU, "CR39", 10579},      /* A§6, spec 10581-10589 — lock key 101xxxxx / A5H */
{SP_CR, 8, 0x3A, 0, 0xBFUL, 0, 0, FU, "CR3A", 10593},                /* A§6, spec 10598-10648 — b6 R */
{SP_CR, 8, 0x3B, 0, 0xFFUL, 0, 0, FU, "CR3B", 10652},                /* A§3, spec 10654-10669 */
{SP_CR, 8, 0x3C, 0, 0xFFUL, 0, 0, FU, "CR3C", 10680},                /* A§3, spec 10682-10694 */
{SP_CR, 8, 0x3F, 0, 0, 0, 0, FU, "CR3F", 52546},                     /* DX D13, delta 2546-2557 — read-only process ID "xxH" (value not fixed) */
{SP_CR, 8, 0x40, 0, 0x01UL, 0, 0, F_NOWRITE|FU, "CR40", 52175},      /* A§6/DX D15, spec 10698-10720, delta 2175-2178 — b0 gates S3d regs, only programmable in screen-off/VR (DX); b4 reserved DX; b5 "=1 (Default)", b7-6 "=00b" */
{SP_CR, 8, 0x41, 0, 0xFFUL, 0, 0, FU, "CR41", 10733},                /* A§6, spec 10735-10743 — BIOS flag */
{SP_CR, 8, 0x42, 0, 0x20UL, 0, 0, FU, "CR42", 10747},                /* A§3, spec 10752-10761 — only b5 interlace */
{SP_CR, 8, 0x43, 0, 0x84UL, 0, 0, FU, "CR43", 10776},                /* A§3, spec 10781-10796 — b7, b2 */

/* ===== A §8 Hardware cursor ===== */
{SP_CR, 8, 0x45, 0, 0x11UL, 0, 0, FU, "CR45", 10800},                /* A§8, spec 10805-10822 — b0, b4; reading resets colour stack pointer */
{SP_CR, 8, 0x46, 0, 0x07UL, 0, 0, FU, "CR46", 10835},                /* A§8, spec 10840-10848 — X bits 10-8 */
{SP_CR, 8, 0x47, 0, 0xFFUL, 0, 0, FU, "CR47", 10835},                /* A§8, spec 10840-10846 — X bits 7-0 */
{SP_CR, 8, 0x48, 0, 0x07UL, 0, 0, FU, "CR48", 10852},                /* A§8, spec 10857-10866 — Y bits 10-8 (latches position) */
{SP_CR, 8, 0x49, 0, 0xFFUL, 0, 0, FU, "CR49", 10852},                /* A§8, spec 10857-10863 — Y bits 7-0 */
{SP_CR, 8, 0x4A, 0, 0xFFUL, 0, 0, F_SILENT|FU, "CR4A", 10870},       /* A§8, spec 10875-10884, 7314-7318 — 3-deep write stack; read semantics not stated */
{SP_CR, 8, 0x4B, 0, 0xFFUL, 0, 0, F_SILENT|FU, "CR4B", 10895},       /* A§8, spec 10900-10909 — same stack question */
{SP_CR, 8, 0x4C, 0, 0x0FUL, 0, 0, FU, "CR4C", 10913},                /* A§8, spec 10918-10926 "Bits 11-0" (4 bits in CR4C) vs table 17864 "12-0"; body wins */
{SP_CR, 8, 0x4D, 0, 0xFFUL, 0, 0, FU, "CR4D", 10913},                /* A§8, spec 10918-10924 */
{SP_CR, 8, 0x4E, 0, 0x3FUL, 0, 0, FU, "CR4E", 10930},                /* A§8, spec 10935-10943 — b7-6 R */
{SP_CR, 8, 0x4F, 0, 0x3FUL, 0, 0, FU, "CR4F", 10954},                /* A§8, spec 10959-10967 — b7-6 R */

/* ===== A §7/§6 System control / extension CR51-CR6F ===== */
{SP_CR, 8, 0x51, 0, 0x3FUL, 0, 0, FU, "CR51", 10973},                /* A§7, spec 10978-10996 — b7-6 R */
{SP_CR, 8, 0x52, 0, 0xFBUL, 0, 0, FU, "CR52", 52179},                /* A§6, spec 11009-11020, delta 2179 — BIOS flag; b2 "No VL-Bus GIP" on DX: excluded */
{SP_CR, 8, 0x53, 0, 0x7EUL, 0, 0, F_NOWRITE|FU, "CR53", 11024},      /* A§7, spec 11029-11068, delta 2180 — MMIO select: the test itself toggles b4 */
{SP_CR, 8, 0x54, 0, 0x03UL, 0, 0, FU, "CR54", 11074},                /* A§7, spec 11079-11093 — b7-2 R */
{SP_CR, 8, 0x55, 0, 0x94UL, 0, 0, FU, "CR55", 11099},                /* A§8/§9, spec 11104-11142 — b7, b4, b2 */
{SP_CR, 8, 0x56, 0, 0x06UL, 0, 0, FU, "CR56", 11146},                /* A§11, spec 11151-11166 — b2-1 sync tri-state */
{SP_CR, 8, 0x58, 0, 0x93UL, 0, 0, F_NOWRITE|FU, "CR58", 52190},      /* A§7, spec 11177-11218, delta 2190 — linear window enable/size gates A000 decode (11202-11206), b7 RAS precharge; b3 reserved DX */
{SP_CR, 8, 0x59, 0, 0xFFUL, 0, 0, F_NOWRITE|FU, "CR59", 11229},      /* A§7, spec 11231-11264 — LFB position (= BAR0 b31-16, 16938-16940): moving the aperture */
{SP_CR, 8, 0x5A, 0, 0xFFUL, 0, 0, F_NOWRITE|FU, "CR5A", 11229},      /* A§7, spec 11231-11264 */
{SP_CR, 8, 0x5C, 0, 0xFFUL, 0, 0, FU, "CR5C", 11275},                /* A§10, spec 11277-11287 — general output port */
{SP_CR, 8, 0x5D, 0, 0x7FUL, 0, 0, FU, "CR5D", 11291},                /* A§3, spec 11296-11315 — b7 R */
{SP_CR, 8, 0x5E, 0, 0x57UL, 0, 0, FU, "CR5E", 11326},                /* A§3, spec 11331-11350 — b7,b5,b3 R */
{SP_CR, 8, 0x61, 0, 0x60UL, 0, 0, FU, "CR61", 11354},                /* A§7, spec 11359-11369 — b6-5 only */
{SP_CR, 8, 0x65, 0, 0x1CUL, 0, 0, FU, "CR65", 11382},                /* A§9, spec 11387-11408 — b2 DAC MMIO (body) vs table 17964 "2-0 Reserved"; Delay BLANK "Bits 4-3" with 3-bit codes, diagram b5-3: b5 excluded */
{SP_CR, 8, 0x66, 0, 0xEBUL, 0, 0, F_NOWRITE|FU, "CR66", 52194},      /* A§11/DX D15/D29, spec 11414-11465, delta 2191-2199 — b1 S3d+MIU soft reset; b0 screen-off only; b5 load control (DX) */
{SP_CR, 8, 0x67, 0, 0xFDUL, 0, 0, FU, "CR67", 11469},                /* A§9, spec 11474-11509 — b1 R */
{SP_CR, 8, 0x68, 0, 0x70UL, 0, 0, FU, "CR68", 11513},                /* A§11, spec 11515-11566 — only b6-4 BIOS area; b3-0 DRAM timing left out (safety); b7 R */
{SP_CR, 8, 0x69, 0, 0x0FUL, 0, 0, FU, "CR69", 11570},                /* A§3, spec 11575-11583 "Bits 3-0" vs table 18001 "4-0" and 10317: b4 excluded */
{SP_CR, 8, 0x6A, 0, 0x3FUL, 0, 0, FU, "CR6A", 11596},                /* A§7, spec 11601-11612 — b7-6 R */
{SP_CR, 8, 0x6B, 0, 0xFFUL, 0, 0, FU, "CR6B", 11618},                /* A§6, spec 11620-11628 */
{SP_CR, 8, 0x6C, 0, 0xFFUL, 0, 0, FU, "CR6C", 11632},                /* A§6, spec 11634-11642 */
{SP_CR, 8, 0x6D, 0, 0, 0, 0, F_SILENT|FU, "CR6D", 11653},            /* A§6, spec 11660-11664 "Bits 7-0 Reserved" vs table 18010-18011 "Used by the video BIOS R/W" */
{SP_CR, 8, 0x6E, 0, 0, 0, 0, F_SILENT|FU, "CR6E", 11669},            /* A§9, spec 11671-11682 — "Read/Write", but a read is the signature (§8.7 3532-3575; virgeres sig_*) and what a write stores is unstated */
{SP_CR, 8, 0x6F, 0, 0x06UL, 0, 0, FU, "CR6F", 52200},                /* A§11/DX D12, spec 11686-11735, delta 2200-2201 — b2-1 serial port I/O select; b0 DX/GX pinout strap and b4-3 WE delay left out (safety); b7-5 R */

/* ===== DX §1 new CRs (CR72, CR80-CR87, CR90-CR93) ===== */
{SP_CR, 8, 0x72, 0, 0, 0, 0, F_SILENT|FU, "CR72", 51885},            /* DX D44, delta 1885-1887 — named in §3.2.5 only, no definition in §4.2 (DX §3.3 g) */
{SP_CR, 8, 0x80, 0, 0x1CUL, 0, 0, FU, "CR80", 52561},                /* DX D23, delta 2561-2586 — b4-2 drive current; b7-5, b1-0 R */
{SP_CR, 8, 0x81, 0, 0xFFUL, 0, 0, FU, "CR81", 52597},                /* DX D10, delta 2597-2608 — shadow of PCI 2Ch */
{SP_CR, 8, 0x82, 0, 0xFFUL, 0, 0, FU, "CR82", 52612},                /* DX D10, delta 2612-2623 — shadow of PCI 2Dh */
{SP_CR, 8, 0x83, 0, 0xFFUL, 0, 0, FU, "CR83", 52627},                /* DX D10, delta 2627-2638 — shadow of PCI 2Eh */
{SP_CR, 8, 0x84, 0, 0xFFUL, 0, 0, FU, "CR84", 52649},                /* DX D10, delta 2649-2660 — shadow of PCI 2Fh */
{SP_CR, 8, 0x85, 0, 0x07UL, 0, 0, FU, "CR85", 52664},                /* DX D43, delta 2664-2680 — b7-3 R */
{SP_CR, 8, 0x86, 0, 0xFFUL, 0, 0, FU, "CR86", 52691},                /* DX D22, delta 2691-2716 — b7 DPSD, b6-0 power-up time */
{SP_CR, 8, 0x87, 0, 0x01UL, 0, 0, FU, "CR87", 52720},                /* DX D39, delta 2720-2737 — b0 DUV */
{SP_CR, 8, 0x90, 0, 0x87UL, 0, 0, FU, "CR90", 52748},                /* DX D45, delta 2748-2765 — b7 EL1, b2-0 L1 10-8 */
{SP_CR, 8, 0x91, 0, 0xFFUL, 0, 0, FU, "CR91", 52769},                /* DX D45, delta 2769-2785 */
{SP_CR, 8, 0x92, 0, 0x87UL, 0, 0, FU, "CR92", 52796},                /* DX D45, delta 2796-2813 (2806-2807 says "primary" — typo, DX §3.3 h) */
{SP_CR, 8, 0x93, 0, 0xFFUL, 0, 0, FU, "CR93", 52817},                /* DX D45, delta 2817-2833 */

/* ===== C §1-§5 Streams processor 8180-81FC (MMIO) ===== */
{SP_MMIO, 32, 0x8180, 0, 0x77000000UL, 0, 0, FU, "MM8180", 14445},   /* C§2, spec 14450-14476 — b30-28 PSFC, b26-24 PSIDF */
{SP_MMIO, 32, 0x8184, 0, 0x37FFFFFFUL, 0, 0, FU, "MM8184", 52202},   /* C§5/DX D35, spec 14487-14522, delta 2202-2205 — b29 key-on-index added by DX; b27, b31-30 R */
{SP_MMIO, 32, 0x8190, 0, 0xF7000FFFUL, 0, 0, FU, "MM8190", 52206},   /* C§3/DX D40, spec 14533-14578, delta 2206-2208 — b31 luma-only added by DX; b27, b23-12 R */
{SP_MMIO, 32, 0x8194, 0, 0x00FFFFFFUL, 0, 0, FU, "MM8194", 14589},   /* C§5, spec 14594-14606 */
{SP_MMIO, 32, 0x8198, 0, 0x07FF07FFUL, 0, 0, FU, "MM8198", 14610},   /* C§4, spec 14615-14638 (diagram swaps K1/K2 labels; mask same) */
{SP_MMIO, 32, 0x819C, 0, 0x9F1F9FFFUL, 0, 0, FU, "MM819C", 52844},   /* DX D41, delta 2844-2913 — b31 HSE, b28-24, b20-16, b15 BCE, b12-8, b7-0; b30-29, b23-21, b14-13 R */
{SP_MMIO, 32, 0x81A0, 0, 0x07001C1CUL, 0, 0, FU, "MM81A0", 14648},   /* C§5, spec 14653-14690 — b26-24, b12-10, b4-2 */
{SP_MMIO, 32, 0x81C0, 0, 0x003FFFFFUL, 0, 0, FU, "MM81C0", 14701},   /* C§2, spec 14706-14718 */
{SP_MMIO, 32, 0x81C4, 0, 0x003FFFFFUL, 0, 0, FU, "MM81C4", 14722},   /* C§2, spec 14727-14740 */
{SP_MMIO, 32, 0x81C8, 0, 0x00000FFFUL, 0, 0, FU, "MM81C8", 14751},   /* C§2, spec 14756-14768 */
{SP_MMIO, 32, 0x81CC, 0, 0x00000077UL, 0, 0, FU, "MM81CC", 52209},   /* C§6/DX D29, spec 14772-14838, delta 2209-2213 — b7 auto-clears (DX) so not rw; b3 R */
{SP_MMIO, 32, 0x81D0, 0, 0x003FFFF8UL, 0, 0, FU, "MM81D0", 14849},   /* C§6, spec 14854-14866 — "must be quadword aligned": b2-0 not written */
{SP_MMIO, 32, 0x81D4, 0, 0x003FFFF8UL, 0, 0, FU, "MM81D4", 14870},   /* C§6, spec 14875-14888 — quadword aligned */
{SP_MMIO, 32, 0x81D8, 0, 0x00000FFFUL, 0, 0, FU, "MM81D8", 14899},   /* C§4, spec 14904-14916 */
{SP_MMIO, 32, 0x81DC, 0, 0xDFF81FF8UL, 0, 0, FU, "MM81DC", 14920},   /* C§6, spec 14932-14987 — b31,b30,b28-19,b12-3 (table 18545 misnames it "Blend Control") */
{SP_MMIO, 32, 0x81E0, 0, 0x000007FFUL, 0, 0, FU, "MM81E0", 14991},   /* C§4, spec 14996-15008 */
{SP_MMIO, 32, 0x81E4, 0, 0x000007FFUL, 0, 0, FU, "MM81E4", 15017},   /* C§4, spec 15022-15035 */
{SP_MMIO, 32, 0x81E8, 0, 0x0000EFFFUL, 0, 0, FU, "MM81E8", 52214},   /* C§4/DX D36-38, spec 15039-15056, delta 2214-2227 — b15-13 added by DX; b12 R */
{SP_MMIO, 32, 0x81EC, 0, 0x003C0000UL, 0, 0, FU, "MM81EC", 15067},   /* C§6, spec 15072-15106 — b21-18 */
{SP_MMIO, 32, 0x81F0, 0, 0x07FF07FFUL, 0, 0, FU, "MM81F0", 15117},   /* C§2, spec 15122-15138 */
{SP_MMIO, 32, 0x81F4, 0, 0x07FF07FFUL, 0, 0, FU, "MM81F4", 15142},   /* C§2, spec 15147-15163 */
{SP_MMIO, 32, 0x81F8, 0, 0x07FF07FFUL, 0, 0, FU, "MM81F8", 15174},   /* C§4, spec 15179-15195 */
{SP_MMIO, 32, 0x81FC, 0, 0x07FF07FFUL, 0, 0, FU, "MM81FC", 15199},   /* C§4, spec 15204-15220 */

/* ===== C §6/§7 Memory port controller 8200-8224 ===== */
{SP_MMIO, 32, 0x8200, 0, 0x0001F7DFUL, 0, 0, FU, "MM8200", 52228},   /* C§6/DX D42, spec 15251-15292, delta 2228-2257 — b16-12, b10-6, b4-0 (DX encodings; only listed codes legal) */
{SP_MMIO, 32, 0x8204, 0, 0x00000787UL, 0, 0, F_NOWRITE|FU, "MM8204", 52273}, /* C§6/DX D26, spec 15303-15346, delta 2258-2281 — DRAM timing; b30 "Reserved = 1, must not be changed"; b27-29/b31 GX only */
{SP_MMIO, 32, 0x8208, 0, 0x0001FFFFUL, 0, 0, FU, "MM8208", 15357},   /* C§6, spec 15362-15385 — b16-0 */
{SP_MMIO, 32, 0x820C, 0, 0xFFFFFFFFUL, 0, 0, FU, "MM820C", 15396},   /* C§6, spec 15401-15425 */
{SP_MMIO, 32, 0x8220, 0, 0x007FFFF8UL, 0, 0, FU, "MM8220", 15436},   /* C§7, spec 15444-15457 — b2-0 "Reserved = 0" */
{SP_MMIO, 32, 0x8224, 0, 0x0FF80FF8UL, 0, 0, FU, "MM8224", 52282},   /* C§7/DX D33, spec 15461-15512, delta 2282 — b1-0 ATC reserved on DX; b2, b18-16 "Reserved = 0" */

/* ===== A §11 Misc MMIO 8504-8510 ===== */
{SP_MMIO, 32, 0x8504, 0, 0, 0, 0, F_NOWRITE|FU, "MM8504", 52283},    /* A§11/DX D30, spec 15533-15701, delta 2283-2284 — read = status (runtime), write = clear/enable/S3d reset; R b31-24 = MM8508_31-24 (relation, not judged) */
{SP_MMIO, 32, 0x8508, 0, 0xFF000000UL, 0, 0, FU, "MM8508", 52917},  /* DX D31, delta 2917-2935 — b31-24 scratch; 2922 "bits 13-0 same as MM8504" vs 2930 "23-0 Reserved": low bits not judged */
{SP_MMIO, 32, 0x850C, 0, 0x00000013UL, 0, 0, F_NOWRITE|FU, "MM850C", 15705}, /* A§11, spec 15710-15759 — b0 enhanced enable, b1 read-DMA reset, b4 linear enable (table 18716 "3-1 Reserved"); b9-6 FIFO status runtime */
{SP_MMIO, 32, 0x8510, 0, 0x00000001UL, 0, 0, FU, "MM8510", 52941},  /* DX D32, delta 2941-2958 — b0 wake-up (ORed with 3C3_0) */

/* ===== C §7 DMA 8580-859C ===== */
{SP_MMIO, 32, 0x8580, 0, 0xFFFFFFFEUL, 0, 0, FU, "MM8580", 15807},   /* C§7, spec 15812-15830 — b31-2 address, b1 direction; b0 R */
{SP_MMIO, 32, 0x8584, 0, 0x00FFFFFCUL, 0, 0, FU, "MM8584", 15841},   /* C§7, spec 15846-15858 */
{SP_MMIO, 32, 0x8588, 0, 0x00000001UL, 0, 0, F_NOWRITE|FU, "MM8588", 15862}, /* C§7, spec 15867-15880 — b0 starts video DMA, cleared by HW at completion */
{SP_MMIO, 32, 0x8590, 0, 0xFFFFF002UL, 0, 0, FU, "MM8590", 15895},   /* C§7, spec 15900-15918 — b31-12 base, b1 size */
{SP_MMIO, 32, 0x8594, 0, 0x0001FFFCUL, 0, 0, FU, "MM8594", 15929},   /* C§7, spec 15934-15951, delta 2285 — b16 WPU, b15-2 write pointer (DMA off) */
{SP_MMIO, 32, 0x8598, 0, 0x0000FFFCUL, 0, 0, FU, "MM8598", 15955},   /* C§7, spec 15960-15977 — auto-updated only while DMA runs */
{SP_MMIO, 32, 0x859C, 0, 0x00000001UL, 0, 0, F_NOWRITE|FU, "MM859C", 15988}, /* C§7, spec 15993-16003 — b0 starts command DMA */

/* ===== C §8 LPB FF00-FF5C ===== */
{SP_MMIO, 32, 0xFF00, 0, 0x67F346FFUL, 0, 0, F_NOWRITE|FU, "MMFF00", 52322}, /* C§8/DX D46-50, spec 16033-16166, delta 2322-2379 — b0 enable, b4 reset, b13-11 write-only triggers; b31/b28 R status */
{SP_MMIO, 32, 0xFF04, 0, 0, 0, 0, FU, "MMFF04", 52380},              /* C§8/DX D51, spec 16177-16248, delta 2380-2403 — read-only FIFO/pointer status (runtime) */
{SP_MMIO, 32, 0xFF08, 0, 0x010F0000UL, 0, 0, FU, "MMFF08", 16252},   /* C§8, spec 16257-16322 — b24, b19-16 masks; b3-0 status W1C */
{SP_MMIO, 32, 0xFF0C, 0, 0x003FFFF8UL, 0, 0, FU, "MMFF0C", 16333},   /* C§8, spec 16338-16352 — "must start on an 8-byte boundary": b2-0 not written */
{SP_MMIO, 32, 0xFF10, 0, 0x003FFFF8UL, 0, 0, FU, "MMFF10", 16356},   /* C§8, spec 16361-16376 — 8-byte boundary */
{SP_MMIO, 32, 0xFF14, 0, 0x00FFFFFFUL, 0, 0, FU, "MMFF14", 16387},   /* C§8, spec 16392-16408 — b23-21 TT, b20-0 address */
{SP_MMIO, 32, 0xFF18, 0, 0xFFFFFFFFUL, 0, 0, F_NOWRITE|FU, "MMFF18", 16412}, /* C§8, spec 16417-16426 — write triggers a Scenic/MX2 transaction */
{SP_MMIO, 32, 0xFF1C, 0, 0x0000000FUL, 0, 0, FU, "MMFF1C", 16437},   /* C§8, spec 16442-16462 — b3-0 GOP; b7-4 GIP read-only input */
{SP_MMIO, 32, 0xFF20, 0, 0x00000013UL, 0, 0, FU, "MMFF20", 16473},   /* C§8, spec 16478-16544 — b4 SPE, b1-0 SDW/SCW; b3-2, b12-8 read-only pin/mirror state */
{SP_MMIO, 32, 0xFF24, 0, 0x01FF0FFFUL, 0, 0, FU, "MMFF24", 16548},   /* C§8, spec 16553-16579 */
{SP_MMIO, 32, 0xFF28, 0, 0x01FF0FFFUL, 0, 0, FU, "MMFF28", 52404},   /* C§8/DX D47, spec 16590-16613, delta 2404-2425 — same fields, new pass-through meaning */
{SP_MMIO, 32, 0xFF2C, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMFF2C", 52426},   /* C§8/DX D46, spec 16624-16642, delta 2426 */
{SP_MMIO, 32, 0xFF30, 0, 0, 0, 0, F_SILENT|FU, "MMFF30", 16646},     /* C§8, spec 16648-16663 "Read/Write 31-0" vs table 18897-18898 "7-0 R" */
{SP_MMIO, 32, 0xFF34, 0, 0x00000FF8UL, 0, 0, FU, "MMFF34", 16674},   /* C§8, spec 16679-16692 — "each line must begin on an 8-byte boundary": b2-0 not written */
{SP_MMIO, 32, 0xFF40, 0, 0, 0, 0, F_NOWRITE|F_SILENT|FU, "MMFF40", 16696}, /* C§8, spec 16698-16714 — output FIFO (FF40-FF5C): writes push data, no read semantics */

/* ===== B §3 Colour pattern RAM ===== */
{SP_MMIO, 32, 0xA000, 0, 0, 0, 0, F_SILENT|FU, "MMA000", 5827},      /* B§3, Table 15-1 5827 "A000-A1FF" vs §19.2 11833-11846 "starts at A100" */
{SP_MMIO, 32, 0xA100, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMA100", 11833},   /* B§3, spec 11833-11846, table 18041 — first pattern dword */
{SP_MMIO, 32, 0xA13C, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMA13C", 11833},   /* B§3, spec 11833 — last dword at 8 bpp */
{SP_MMIO, 32, 0xA17C, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMA17C", 11833},   /* B§3, spec 11833 — last dword at 16 bpp */
{SP_MMIO, 32, 0xA1BC, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMA1BC", 11833},   /* B§3, spec 11833, table 18046 — last dword at 24 bpp */

/* ===== B §4/§5 S3d 2D (A4xx view; A8xx/ACxx aliases) ===== */
{SP_MMIO, 32, 0xA4D4, 0, 0x003FFFF8UL, 0, 0, FU, "MMA4D4", 11879},   /* B§4, spec 11880-11893 — b2-0 "Reserved = 0" */
{SP_MMIO, 32, 0xA4D8, 0, 0x003FFFF8UL, 0, 0, FU, "MMA4D8", 11906},   /* B§4, spec 11908-11923 — b2-0 "Reserved = 0" */
{SP_MMIO, 32, 0xA4DC, 0, 0x07FF07FFUL, 0, 0, FU, "MMA4DC", 11939},   /* B§4, spec 11941-11960 (body R=10-0/L=26-16 vs table 18063: mask same) */
{SP_MMIO, 32, 0xA4E0, 0, 0x07FF07FFUL, 0, 0, FU, "MMA4E0", 11973},   /* B§4, spec 11975-11995 */
{SP_MMIO, 32, 0xA4E4, 0, 0x0FF80FF8UL, 0, 0, FU, "MMA4E4", 12001},   /* B§4, spec 12003-12026 — stride "bits 2-0 must be 000b" */
{SP_MMIO, 32, 0xA4E8, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMA4E8", 12036},   /* B§4, spec 12038-12052 */
{SP_MMIO, 32, 0xA4EC, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMA4EC", 12060},   /* B§4, spec 12062-12076 */
{SP_MMIO, 32, 0xA4F0, 0, 0x00FFFFFFUL, 0, 0, FU, "MMA4F0", 12091},   /* B§4, spec 12093-12125 — b31-24 R */
{SP_MMIO, 32, 0xA4F4, 0, 0x00FFFFFFUL, 0, 0, FU, "MMA4F4", 12131},   /* B§4, spec 12133-12166 */
{SP_MMIO, 32, 0xA4F8, 0, 0x00FFFFFFUL, 0, 0, FU, "MMA4F8", 12172},   /* B§4, spec 12174-12207 */
{SP_MMIO, 32, 0xA4FC, 0, 0x00FFFFFFUL, 0, 0, FU, "MMA4FC", 12213},   /* B§4, spec 12215-12258 */
{SP_MMIO, 32, 0xA500, 0, 0xFFFE3FFFUL, 0, 0, F_NOWRITE|FU, "MMA500", 12263}, /* B§5, spec 12265-12436 — AE=0 executes on write (12268-12271); b16-14 R */
{SP_MMIO, 32, 0xA504, 0, 0x07FF07FFUL, 0, 0, FU, "MMA504", 12442},   /* B§4, spec 12444-12467 */
{SP_MMIO, 32, 0xA508, 0, 0x07FF07FFUL, 0, 0, FU, "MMA508", 12471},   /* B§4, spec 12473-12502 */
{SP_MMIO, 32, 0xA50C, 0, 0x07FF07FFUL, 0, 0, F_NOWRITE|FU, "MMA50C", 12508}, /* B§4, spec 12510-12531 — last BitBLT reg: starts the command when AE=1 (12273-12276) */

/* ===== B §7 2D line (A96C-A97C) ===== */
{SP_MMIO, 32, 0xA96C, 0, 0x07FF07FFUL, 0, 0, FU, "MMA96C", 12544},   /* B§7, spec 12546-12565 — b15-11 / b31-27 sign bits "must be 0" */
{SP_MMIO, 32, 0xA970, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMA970", 12590},   /* B§7, spec 12592-12606 — S11.20 signed */
{SP_MMIO, 32, 0xA974, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMA974", 12611},   /* B§7, spec 12613-12640 — S11.20 signed */
{SP_MMIO, 32, 0xA978, 0, 0x000007FFUL, 0, 0, FU, "MMA978", 12646},   /* B§7, spec 12648-12664 */
{SP_MMIO, 32, 0xA97C, 0, 0x800007FFUL, 0, 0, F_NOWRITE|FU, "MMA97C", 12668}, /* B§7, spec 12670-12690 — last line reg: autoexecute trigger */

/* ===== B §8 2D polygon (AD68-AD7C) ===== */
{SP_MMIO, 32, 0xAD68, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMAD68", 12700},   /* B§8, spec 12702-12716 */
{SP_MMIO, 32, 0xAD6C, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMAD6C", 12721},   /* B§8, spec 12723-12750 — S11.20 signed */
{SP_MMIO, 32, 0xAD70, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMAD70", 12755},   /* B§8, spec 12757-12771 */
{SP_MMIO, 32, 0xAD74, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMAD74", 12776},   /* B§8, spec 12778-12805 */
{SP_MMIO, 32, 0xAD78, 0, 0x000007FFUL, 0, 0, FU, "MMAD78", 12810},   /* B§8, spec 12812-12829 */
{SP_MMIO, 32, 0xAD7C, 0, 0x300007FFUL, 0, 0, F_NOWRITE|FU, "MMAD7C", 12833}, /* B§8, spec 12835-12876 — last polygon reg: autoexecute trigger */

/* ===== B §9/§10 S3d 3D common + CMD_SET (B4xx view; B0xx aliases) ===== */
{SP_MMIO, 32, 0xB4D4, 0, 0x003FFFF8UL, 0, 0, FU, "MMB4D4", 12891},   /* B§9, spec 12893-12911 — b2-0 "Reserved = 0" */
{SP_MMIO, 32, 0xB4D8, 0, 0x003FFFF8UL, 0, 0, FU, "MMB4D8", 12915},   /* B§9, spec 12917-12936 */
{SP_MMIO, 32, 0xB4DC, 0, 0x07FF07FFUL, 0, 0, FU, "MMB4DC", 12946},   /* B§9, spec 12948-12969 */
{SP_MMIO, 32, 0xB4E0, 0, 0x07FF07FFUL, 0, 0, FU, "MMB4E0", 12973},   /* B§9, spec 12975-13005 */
{SP_MMIO, 32, 0xB4E4, 0, 0x0FF80FF8UL, 0, 0, FU, "MMB4E4", 13009},   /* B§9, spec 13011-13032 — stride b2-0 shown 0 */
{SP_MMIO, 32, 0xB4E8, 0, 0x00000FF8UL, 0, 0, FU, "MMB4E8", 13036},   /* B§9, spec 13038-13063 — Z stride b2-0 shown 0 */
{SP_MMIO, 32, 0xB4EC, 0, 0x003FFFF8UL, 0, 0, FU, "MMB4EC", 13067},   /* B§9, spec 13069-13087 — b2-0 "Reserved = 0" */
{SP_MMIO, 32, 0xB4F0, 0, 0x00FFFFFFUL, 0, 0, FU, "MMB4F0", 13091},   /* B§9/DX D56, spec 13093-13128, delta 2288-2290 — meaningless in DX mode but still storage */
{SP_MMIO, 32, 0xB4F4, 0, 0x00FFFFFFUL, 0, 0, FU, "MMB4F4", 13132},   /* B§9, spec 13134-13153 (body says "B0F4H (3D Triangle)" — typo for B4F4) */
{SP_MMIO, 32, 0xB4F8, 0, 0x00FFFFFFUL, 0, 0, FU, "MMB4F8", 13164},   /* B§9, spec 13166-13184 */
{SP_MMIO, 32, 0xB4FC, 0, 0x00FFFFFFUL, 0, 0, FU, "MMB4FC", 13188},   /* B§9, spec 13190-13208 */
{SP_MMIO, 32, 0xB500, 0, 0xFFFFFFFFUL, 0, 0, F_NOWRITE|FU, "MMB500", 13219}, /* B§10/DX D55-56, spec 13221-13373, delta 2287-2290 — AE=0 executes on write */

/* ===== B §11 3D line (B144-B17C) ===== */
{SP_MMIO, 32, 0xB144, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMB144", 13386},   /* B§11, spec 13388-13401 — S8.7 deltas */
{SP_MMIO, 32, 0xB148, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMB148", 13407},   /* B§11, spec 13409-13422 */
{SP_MMIO, 32, 0xB14C, 0, 0x7FFF7FFFUL, 0, 0, FU, "MMB14C", 13435},   /* B§11, spec 13437-13456 — "S must be 0" (b31, b15) */
{SP_MMIO, 32, 0xB150, 0, 0x7FFF7FFFUL, 0, 0, FU, "MMB150", 13458},   /* B§11, spec 13460-13474 — S must be 0 */
{SP_MMIO, 32, 0xB158, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMB158", 13488},   /* B§11, spec 13490-13499 */
{SP_MMIO, 32, 0xB15C, 0, 0x7FFFFFFFUL, 0, 0, FU, "MMB15C", 13505},   /* B§11, spec 13507-13518 — S16.15, S must be 0 */
{SP_MMIO, 32, 0xB16C, 0, 0x07FF07FFUL, 0, 0, FU, "MMB16C", 13530},   /* B§11, spec 13532-13547 — sign bits shown 0 */
{SP_MMIO, 32, 0xB170, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMB170", 13555},   /* B§11, spec 13557-13566 */
{SP_MMIO, 32, 0xB174, 0, 0x7FFFFFFFUL, 0, 0, FU, "MMB174", 13579},   /* B§11, spec 13581-13592 — S11.20, S must be 0 */
{SP_MMIO, 32, 0xB178, 0, 0x000007FFUL, 0, 0, FU, "MMB178", 13597},   /* B§11, spec 13599-13615 */
{SP_MMIO, 32, 0xB17C, 0, 0x800007FFUL, 0, 0, F_NOWRITE|FU, "MMB17C", 13626}, /* B§11, spec 13628-13643 (header says "AB1CH" — typo) — last 3D-line reg: autoexecute trigger */

/* ===== B §12 3D triangle (B504-B57C) ===== */
{SP_MMIO, 32, 0xB504, 0, 0xFFCFFFFFUL, 0, 0, FU, "MMB504", 52294},   /* B§12/DX D54, spec 13649-13667, delta 2291-2295 — b31-22 L0 (DX); b21 contested (1998/2294 "31-22" vs 2004 "31-21"); b20 R */
{SP_MMIO, 32, 0xB508, 0, 0xE00FFFFFUL, 0, 0, FU, "MMB508", 52309},   /* B§12/DX D53, spec 13678-13696, delta 2306-2313 — b31-29 DX mode select; b28-20 R */
{SP_MMIO, 32, 0xB50C, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMB50C", 13700},   /* B§12, spec 13702-13711 — S12.19 */
{SP_MMIO, 32, 0xB510, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMB510", 13727},   /* B§12, spec 13729-13738 */
{SP_MMIO, 32, 0xB514, 0, 0x7FFFFFFFUL, 0, 0, FU, "MMB514", 13747},   /* B§12, spec 13749-13762 — S12.19, S must be 0 */
{SP_MMIO, 32, 0xB518, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMB518", 13774},   /* B§12, spec 13776-13785 */
{SP_MMIO, 32, 0xB51C, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMB51C", 52314},   /* B§12/DX D57, spec 13792-13803, delta 2314 — S23.8 in DX mode, all bits still R/W */
{SP_MMIO, 32, 0xB520, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMB520", 52315},   /* B§12/DX D57, spec 13820-13831, delta 2315 */
{SP_MMIO, 32, 0xB524, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMB524", 13841},   /* B§12, spec 13843-13852 */
{SP_MMIO, 32, 0xB528, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMB528", 52316},   /* B§12/DX D57, spec 13866-13877, delta 2316 */
{SP_MMIO, 32, 0xB52C, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMB52C", 52317},   /* B§12/DX D57, spec 13887-13898, delta 2317 */
{SP_MMIO, 32, 0xB530, 0, 0x7FFFFFFFUL, 0, 0, FU, "MMB530", 13915},   /* B§12, spec 13917-13926 — S4.27, b31 shown 0 in the diagram */
{SP_MMIO, 32, 0xB534, 0, 0x7FFFFFFFUL, 0, 0, FU, "MMB534", 52318},   /* B§12/DX D57, spec 13932-13943, delta 2318-2319 — b31 = 0 (both books) */
{SP_MMIO, 32, 0xB538, 0, 0x7FFFFFFFUL, 0, 0, FU, "MMB538", 52320},   /* B§12/DX D57, spec 13962-13973, delta 2320-2321 — b31 = 0 */
{SP_MMIO, 32, 0xB53C, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMB53C", 13986},   /* B§12, spec 13988-14002 */
{SP_MMIO, 32, 0xB540, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMB540", 14016},   /* B§12, spec 14018-14032 */
{SP_MMIO, 32, 0xB544, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMB544", 14039},   /* B§12, spec 14041-14055 */
{SP_MMIO, 32, 0xB548, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMB548", 14069},   /* B§12, spec 14071-14085 */
{SP_MMIO, 32, 0xB54C, 0, 0x7FFF7FFFUL, 0, 0, FU, "MMB54C", 14092},   /* B§12, spec 14094-14108 — S must be 0 */
{SP_MMIO, 32, 0xB550, 0, 0x7FFF7FFFUL, 0, 0, FU, "MMB550", 14122},   /* B§12, spec 14124-14138 — S must be 0 */
{SP_MMIO, 32, 0xB554, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMB554", 14145},   /* B§12, spec 14147-14156 */
{SP_MMIO, 32, 0xB558, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMB558", 14170},   /* B§12, spec 14172-14181 */
{SP_MMIO, 32, 0xB55C, 0, 0x7FFFFFFFUL, 0, 0, FU, "MMB55C", 14188},   /* B§12, spec 14190-14199 — S must be 0 */
{SP_MMIO, 32, 0xB560, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMB560", 14215},   /* B§12, spec 14217-14226 */
{SP_MMIO, 32, 0xB564, 0, 0x7FFFFFFFUL, 0, 0, FU, "MMB564", 14235},   /* B§12, spec 14237-14246 — b31 shown 0 */
{SP_MMIO, 32, 0xB568, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMB568", 14262},   /* B§12, spec 14264-14273 */
{SP_MMIO, 32, 0xB56C, 0, 0x7FFFFFFFUL, 0, 0, FU, "MMB56C", 14282},   /* B§12, spec 14284-14293 — b31 shown 0 */
{SP_MMIO, 32, 0xB570, 0, 0xFFFFFFFFUL, 0, 0, FU, "MMB570", 14309},   /* B§12, spec 14311-14320 */
{SP_MMIO, 32, 0xB574, 0, 0x7FFFFFFFUL, 0, 0, FU, "MMB574", 14329},   /* B§12, spec 14331-14340 — b31 shown 0 */
{SP_MMIO, 32, 0xB578, 0, 0x000007FFUL, 0, 0, FU, "MMB578", 14354},   /* B§12, spec 14356-14365 "10-0" (table 18430-18431 "31-0"; body wins) */
{SP_MMIO, 32, 0xB57C, 0, 0x87FF07FFUL, 0, 0, F_NOWRITE|FU, "MMB57C", 14371}, /* B§12, spec 14373-14416 — last triangle reg: autoexecute trigger */

/* ===== A §12 PCI configuration space 00-3F ===== */
{SP_PCI, 16, 0x00, 0, 0, 0xFFFFUL, 0x5333UL, 0, "PCI00", 16742},     /* A§12, spec 16744-16754 — hardwired 5333H */
{SP_PCI, 16, 0x02, 0, 0, 0xFFFFUL, 0x8A01UL, 0, "PCI02", 52427},     /* A§12/DX D2, spec 16765-16776, delta 2427 — Device ID 8A01H */
{SP_PCI, 16, 0x04, 0, 0x0027UL, 0, 0, F_NOWRITE, "PCI04", 52428},    /* A§12/DX D8, spec 16780-16811, delta 2428-2429 — command: I/O/MEM decode would vanish */
{SP_PCI, 16, 0x06, 0, 0, 0x0600UL, 0x0200UL, F_NOWRITE, "PCI06", 16822}, /* A§12, spec 16824-16848 — b10-9 DEVSEL "01 hardwired"; b13-12 W1C abort status */
{SP_PCI, 32, 0x08, 0, 0, 0xFFFFFF00UL, 0x03000000UL, 0, "PCI08", 52430}, /* A§12/DX D3, spec 16854-16865, delta 2430 — class 030000, rev xx */
{SP_PCI, 8, 0x0C, 0, 0, 0xFFUL, 0, F_NOWRITE, "PCI0C", 16735},       /* A§12, spec 16735-16736 — not provided: "returns 0" */
{SP_PCI, 8, 0x0D, 0, 0xF8UL, 0x07UL, 0, 0, "PCI0D", 16876},          /* A§12, spec 16878-16896 — b7-3 latency; "the three lsb's are 000b" (table 18956-18959 is a 16-bit view) */
{SP_PCI, 8, 0x0E, 0, 0, 0xFFUL, 0, F_NOWRITE, "PCI0E", 16735},       /* A§12, spec 16735-16736 — header type: returns 0 */
{SP_PCI, 8, 0x0F, 0, 0, 0xFFUL, 0, F_NOWRITE, "PCI0F", 16735},       /* A§12, spec 16735-16736 — BIST: returns 0 */
{SP_PCI, 32, 0x10, 0, 0xFC000000UL, 0x03FFFFFFUL, 0, F_NOWRITE, "PCI10", 16900}, /* A§12, spec 16902-16940 — b31-26 base; "25-4 return 0", b3-0 hardwired 0 (table 18964-18965 "31-23") */
{SP_PCI, 32, 0x14, 0, 0, 0xFFFFFFFFUL, 0, F_NOWRITE, "PCI14", 16735}, /* A§12, spec 16735-16736 — BAR1: returns 0 */
{SP_PCI, 32, 0x18, 0, 0, 0xFFFFFFFFUL, 0, F_NOWRITE, "PCI18", 16735}, /* A§12, spec 16735 — BAR2: returns 0 */
{SP_PCI, 32, 0x1C, 0, 0, 0xFFFFFFFFUL, 0, F_NOWRITE, "PCI1C", 16735}, /* A§12, spec 16735 — BAR3: returns 0 */
{SP_PCI, 32, 0x20, 0, 0, 0xFFFFFFFFUL, 0, F_NOWRITE, "PCI20", 16735}, /* A§12, spec 16735 — BAR4: returns 0 */
{SP_PCI, 32, 0x24, 0, 0, 0xFFFFFFFFUL, 0, F_NOWRITE, "PCI24", 16735}, /* A§12, spec 16735 — BAR5: returns 0 */
{SP_PCI, 32, 0x28, 0, 0, 0xFFFFFFFFUL, 0, F_NOWRITE, "PCI28", 16735}, /* A§12, spec 16735 — CIS pointer: returns 0 */
{SP_PCI, 32, 0x2C, 0, 0, 0, 0, 0, "PCI2C", 52962},                   /* A§12/DX D10, delta 2962-2977 — read-only shadow of CR81-84 (relation, not judged; DB "returns 0" superseded) */
{SP_PCI, 32, 0x30, 0, 0xFFFF0001UL, 0, 0, F_NOWRITE, "PCI30", 16944}, /* A§12, spec 16946-16962 — ROM BAR: b31-16 base, b0 enable; b15-1 R */
{SP_PCI, 32, 0x34, 0, 0, 0xFFFFFFFFUL, 0, F_NOWRITE, "PCI34", 16735}, /* A§12, spec 16735 — capabilities/reserved: returns 0 */
{SP_PCI, 32, 0x38, 0, 0, 0xFFFFFFFFUL, 0, F_NOWRITE, "PCI38", 16735}, /* A§12, spec 16735 — reserved: returns 0 */
{SP_PCI, 8, 0x3C, 0, 0xFFUL, 0, 0, 0, "PCI3C", 16966},               /* A§12, spec 16968-16978 */
{SP_PCI, 8, 0x3D, 0, 0, 0xFFUL, 0x01UL, 0, "PCI3D", 16989},          /* A§12, spec 16991-16994 — hardwired INTA = 1 */
{SP_PCI, 16, 0x3E, 0, 0, 0, 0, F_SILENT, "PCI3E", 17004},            /* A§12, spec 17006 "Read Only" FF04H vs table 18987-18989 "R/W"; never "hardwired" */
};
#define VIRGERB_N (sizeof(virgerb_tab)/sizeof(virgerb_tab[0]))

#undef FU
#endif /* VIRGERB_TAB_H */
