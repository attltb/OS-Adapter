/*
 * OS Adapter DSDT — the i845 board (82845 MCH + AGP bridge 00:01.0 · ICH2: hub bridge 00:1E.0 · LPC 00:1F.0).
 * DESIGN-P4-CLASS §7 P4.  The 90s machines keep dsdt.dsl; acpi_build.c picks by chipset.
 *
 * Interrupt routing (_PRT) is generated from src/guest/pci/board_i845.inc — the same table the emulated lines
 * (pci_irq.c), SeaBIOS's INTERRUPT_LINE and its $PIR use.  PIC mode: links LNKA-LNKH = the LPC's PIRQ
 * routing registers 60h-63h / 68h-6Bh) or, after the OS's _PIC(1), APIC mode (PIRQ n → I/O APIC GSI 16 + n).
 *
 * Compile: cpp -P -x c → iasl -p out → xxd -i → C array (Makefile DSDT_I845_AML_H).
 */
#define LNK_0 LNKA
#define LNK_1 LNKB
#define LNK_2 LNKC
#define LNK_3 LNKD
#define LNK_4 LNKE
#define LNK_5 LNKF
#define LNK_6 LNKG
#define LNK_7 LNKH
#define LNKN(x) LNKN_(x)
#define LNKN_(x) LNK_##x
#define PRT_ROW(dev, a, b, c, d) \
       Package() { dev##ffff, 0, LNKN(a), 0 }, \
       Package() { dev##ffff, 1, LNKN(b), 0 }, \
       Package() { dev##ffff, 2, LNKN(c), 0 }, \
       Package() { dev##ffff, 3, LNKN(d), 0 },
#define PRT_SKIP(dev, a, b, c, d)
/* APIC mode: PIRQ n → I/O APIC GSI 16 + n (ICH2 §2 PIRQ[H:A]#) */
#define GSI_0 0x10
#define GSI_1 0x11
#define GSI_2 0x12
#define GSI_3 0x13
#define GSI_4 0x14
#define GSI_5 0x15
#define GSI_6 0x16
#define GSI_7 0x17
#define GSIN(x) GSIN_(x)
#define GSIN_(x) GSI_##x
#define PRA_ROW(dev, a, b, c, d) \
       Package() { dev##ffff, 0, 0, GSIN(a) }, \
       Package() { dev##ffff, 1, 0, GSIN(b) }, \
       Package() { dev##ffff, 2, 0, GSIN(c) }, \
       Package() { dev##ffff, 3, 0, GSIN(d) },

/* OSA_I845_WIRE(where, ...) → PRT_W<where>; each _PRT turns on only its own bus */
#define OSA_I845_WIRE(w, dev, nr, a, b, c, d) PRT_W##w(dev, a, b, c, d)

DefinitionBlock (
    "dsdt_i845.aml",    // Output Filename
    "DSDT",             // Signature
    0x01,               // DSDT Compliance Revision
    "UDOS  ",           // OEMID (6 chars, space-padded)
    "UDOS845 ",         // TABLE ID (8 chars)
    0x1                 // OEM Revision
    )
{
    Scope(\_SB) {
        Device(PCI0) {
            Name (_HID, EisaId ("PNP0A03"))
            Name (_ADR, 0x00)
            Name (_UID, 1)
#define PRT_W0 ROWFN
#define PRT_W1 PRT_SKIP
#define PRT_W2 PRT_SKIP
#define ROWFN PRT_ROW
            Name(PRTP, Package() {
#include "../pci/board_i845.inc"
            })
#undef ROWFN
#define ROWFN PRA_ROW
            Name(PRTA, Package() {
#include "../pci/board_i845.inc"
            })
#undef ROWFN
#undef PRT_W0
#undef PRT_W1
#undef PRT_W2
            Method(_PRT, 0, NotSerialized) { If (\PICF) { Return (PRTA) } Return (PRTP) }

            Name (_CRS, ResourceTemplate ()
            {
                WordBusNumber (ResourceProducer, MinFixed, MaxFixed, PosDecode,
                    0x0000, 0x0000, 0x00FF, 0x0000, 0x0100, ,, )
                IO (Decode16, 0x0CF8, 0x0CF8, 0x01, 0x08)
                WordIO (ResourceProducer, MinFixed, MaxFixed, PosDecode, EntireRange,
                    0x0000, 0x0000, 0x0CF7, 0x0000, 0x0CF8, ,, , TypeStatic)
                WordIO (ResourceProducer, MinFixed, MaxFixed, PosDecode, EntireRange,
                    0x0000, 0x0D00, 0xFFFF, 0x0000, 0xF300, ,, , TypeStatic)
                DWordMemory (ResourceProducer, PosDecode, MinFixed, MaxFixed, Cacheable, ReadWrite,
                    0x00000000, 0x000A0000, 0x000BFFFF, 0x00000000, 0x00020000,
                    ,, , AddressRangeMemory, TypeStatic)
                DWordMemory (ResourceProducer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
                    0x00000000, 0xC0000000, 0xFEBFFFFF, 0x00000000, 0x3EC00000,
                    ,, , AddressRangeMemory, TypeStatic)
            })

            /* 82845 AGP bridge — the AGP card is device 0 of its bus */
            Device (AGP) {
                Name (_ADR, 0x00010000)
#define PRT_W0 PRT_SKIP
#define PRT_W1 ROWFN
#define PRT_W2 PRT_SKIP
#define ROWFN PRT_ROW
                Name(PRTP, Package() {
#include "../pci/board_i845.inc"
                })
#undef ROWFN
#define ROWFN PRA_ROW
                Name(PRTA, Package() {
#include "../pci/board_i845.inc"
                })
#undef ROWFN
#undef PRT_W0
#undef PRT_W1
#undef PRT_W2
                Method(_PRT, 0, NotSerialized) { If (\PICF) { Return (PRTA) } Return (PRTP) }
                Device (VGA) {
                    Name (_ADR, 0x00000000)
                    Method (_S1D, 0, NotSerialized) { Return (0x00) }
                    Method (_S2D, 0, NotSerialized) { Return (0x00) }
                    Method (_S3D, 0, NotSerialized) { Return (0x00) }
                }
            }

            /* ICH2 hub-to-PCI bridge — the PCI slots */
            Device (HUB) {
                Name (_ADR, 0x001E0000)
#define PRT_W0 PRT_SKIP
#define PRT_W1 PRT_SKIP
#define PRT_W2 ROWFN
#define ROWFN PRT_ROW
                Name(PRTP, Package() {
#include "../pci/board_i845.inc"
                })
#undef ROWFN
#define ROWFN PRA_ROW
                Name(PRTA, Package() {
#include "../pci/board_i845.inc"
                })
#undef ROWFN
#undef PRT_W0
#undef PRT_W1
#undef PRT_W2
                Method(_PRT, 0, NotSerialized) { If (\PICF) { Return (PRTA) } Return (PRTP) }
            }

            /* ICH2 LPC bridge */
            Device (LPC) {
                Name (_ADR, 0x001F0000)

                OperationRegion (PRQA, PCI_Config, 0x60, 0x04)   /* PIRQ[A-D]_ROUT */
                OperationRegion (PRQE, PCI_Config, 0x68, 0x04)   /* PIRQ[E-H]_ROUT */
                OperationRegion (LPCE, PCI_Config, 0xE6, 0x02)   /* LPC_EN */
                Field (LPCE, ByteAcc, NoLock, Preserve)
                {
                    CAEN, 1,        /* COMA */
                    CBEN, 1,        /* COMB */
                    LPEN, 1,        /* LPT */
                    FDEN, 1,        /* FDD */
                    Offset (0x01),
                    ,   2,
                    KBEN, 1,        /* KBC 60/64 */
                }

                Device (RTC)
                {
                    Name (_HID, EisaId ("PNP0B00"))
                    Name (_CRS, ResourceTemplate ()
                    {
                        IO (Decode16, 0x0070, 0x0070, 0x10, 0x02)
                        IRQNoFlags () {8}
                        IO (Decode16, 0x0072, 0x0072, 0x02, 0x06)
                    })
                }

                Device (KBD)
                {
                    Name (_HID, EisaId ("PNP0303"))
                    Method (_STA, 0, NotSerialized) { Return (0x0f) }
                    Name (_CRS, ResourceTemplate ()
                    {
                        IO (Decode16, 0x0060, 0x0060, 0x01, 0x01)
                        IO (Decode16, 0x0064, 0x0064, 0x01, 0x01)
                        IRQNoFlags () {1}
                    })
                }

                Device (MOU)
                {
                    Name (_HID, EisaId ("PNP0F13"))
                    Method (_STA, 0, NotSerialized) { Return (0x0f) }
                    Name (_CRS, ResourceTemplate ()
                    {
                        IRQNoFlags () {12}
                    })
                }

                Device (FDC0)
                {
                    Name (_HID, EisaId ("PNP0700"))
                    Method (_STA, 0, NotSerialized) { If (FDEN) { Return (0x0F) } Return (0x00) }
                    Name (_CRS, ResourceTemplate ()
                    {
                        IO (Decode16, 0x03F2, 0x03F2, 0x00, 0x04)
                        IO (Decode16, 0x03F7, 0x03F7, 0x00, 0x01)
                        IRQNoFlags () {6}
                        DMA (Compatibility, NotBusMaster, Transfer8) {2}
                    })
                }

                Device (LPT)
                {
                    Name (_HID, EisaId ("PNP0400"))
                    Method (_STA, 0, NotSerialized) { If (LPEN) { Return (0x0F) } Return (0x00) }
                    Name (_CRS, ResourceTemplate ()
                    {
                        IO (Decode16, 0x0378, 0x0378, 0x08, 0x08)
                        IRQNoFlags () {7}
                    })
                }

                Device (COM1)
                {
                    Name (_HID, EisaId ("PNP0501"))
                    Name (_UID, 0x01)
                    Method (_STA, 0, NotSerialized) { If (CAEN) { Return (0x0F) } Return (0x00) }
                    Name (_CRS, ResourceTemplate ()
                    {
                        IO (Decode16, 0x03F8, 0x03F8, 0x00, 0x08)
                        IRQNoFlags () {4}
                    })
                }

                Device (COM2)
                {
                    Name (_HID, EisaId ("PNP0501"))
                    Name (_UID, 0x02)
                    Method (_STA, 0, NotSerialized) { If (CBEN) { Return (0x0F) } Return (0x00) }
                    Name (_CRS, ResourceTemplate ()
                    {
                        IO (Decode16, 0x02F8, 0x02F8, 0x00, 0x08)
                        IRQNoFlags () {3}
                    })
                }
            }
        }
    }

    /* PCI interrupt links — PIC mode */
    Scope(\_SB) {
        Field (\_SB.PCI0.LPC.PRQA, ByteAcc, NoLock, Preserve)
        {
            PRQ0, 8, PRQ1, 8, PRQ2, 8, PRQ3, 8
        }
        Field (\_SB.PCI0.LPC.PRQE, ByteAcc, NoLock, Preserve)
        {
            PRQ4, 8, PRQ5, 8, PRQ6, 8, PRQ7, 8
        }

#define DEFINE_LNK(name, prq, uid)                                       \
        Device(name){                                                     \
                Name(_HID, EISAID("PNP0C0F"))                             \
                Name(_UID, uid)                                            \
                Name(_PRS, ResourceTemplate(){                            \
                    IRQ (Level, ActiveLow, Shared) {3,4,5,6,7,9,10,11,12} \
                })                                                         \
                Method (_STA, 0, NotSerialized) {                         \
                    Store (0x0B, Local0)                                   \
                    If (And (0x80, prq, Local1)) { Store (0x09, Local0) } \
                    Return (Local0)                                        \
                }                                                          \
                Method (_DIS, 0, NotSerialized) { Or (prq, 0x80, prq) }   \
                Method (_CRS, 0, NotSerialized) {                         \
                    Name (PRR0, ResourceTemplate ()                        \
                    { IRQ (Level, ActiveLow, Shared) {1} })               \
                    CreateWordField (PRR0, 0x01, TMP)                      \
                    Store (prq, Local0)                                    \
                    If (LLess (Local0, 0x80))                              \
                    { ShiftLeft (One, Local0, TMP) }                       \
                    Else { Store (Zero, TMP) }                             \
                    Return (PRR0)                                           \
                }                                                          \
                Method (_SRS, 1, NotSerialized) {                         \
                    CreateWordField (Arg0, 0x01, TMP)                     \
                    FindSetRightBit (TMP, Local0)                          \
                    Decrement (Local0)                                     \
                    Store (Local0, prq)                                    \
                }                                                          \
        }
        DEFINE_LNK(LNKA, PRQ0, 1)
        DEFINE_LNK(LNKB, PRQ1, 2)
        DEFINE_LNK(LNKC, PRQ2, 3)
        DEFINE_LNK(LNKD, PRQ3, 4)
        DEFINE_LNK(LNKE, PRQ4, 5)
        DEFINE_LNK(LNKF, PRQ5, 6)
        DEFINE_LNK(LNKG, PRQ6, 7)
        DEFINE_LNK(LNKH, PRQ7, 8)
    }

    /* _PIC (ACPI 5.8.1): 0 = 8259 mode (the LNKx links) · 1 = APIC mode (the I/O APIC's GSIs) — every _PRT
     * above picks its table by it (A · DESIGN-P4-CLASS §6). */
    Name (\PICF, Zero)
    Method (\_PIC, 1, NotSerialized) { Store (Arg0, \PICF) }

    /* Sleep type codes — same decoding as dsdt.dsl (piix4_acpi.c SLP_TYP: 1 = S3 · 2 = S4 · 0 = S5) */
    Name (\_S3, Package (0x04) { 0x01, 0x01, Zero, Zero })
    Name (\_S4, Package (0x04) { 0x02, 0x02, Zero, Zero })
    Name (\_S5, Package (0x04) { Zero, Zero, Zero, Zero })
    Method (\_PTS, 1, NotSerialized) {}
    Method (\_WAK, 1, NotSerialized) {
        Return (Package (0x02) { Zero, Zero })
    }
}
