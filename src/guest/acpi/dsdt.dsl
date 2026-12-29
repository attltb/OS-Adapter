/*
 * OS Adapter DSDT.
 *
 * Adapted from Bochs/QEMU acpi-dsdt.dsl (Fabrice Bellard, LGPL).
 * Machine model is identical (i440FX / PIIX3 / PIIX4) so the layout
 * carries over verbatim.  Only HPET (which we don't emulate) was
 * removed; LPT/COM1/COM2 _STA still gates on PX13.DRSx and returns
 * disabled because we don't drive those config bits — acceptable
 * (matches our LPT/COM non-emulation).
 *
 * Compile: cpp -P -x c → iasl -p out → xxd -i → C array.
 */
DefinitionBlock (
    "dsdt.aml",         // Output Filename
    "DSDT",             // Signature
    0x01,               // DSDT Compliance Revision
    "UDOS  ",           // OEMID (6 chars, space-padded)
    "UDOSDSDT",         // TABLE ID (8 chars)
    0x1                 // OEM Revision
    )
{
    Scope (\)
    {
        /* Debug Output — Bochs/QEMU port 0xb044.  We don't hook this
         * port, but writes there are harmless (ioport default = NOP).
         * Kept for ASL source compatibility with upstream debugging
         * helpers. */
        OperationRegion (DBG, SystemIO, 0xb044, 0x04)
        Field (DBG, DWordAcc, NoLock, Preserve)
        {
            DBGL,   32,
        }
    }


    /* PCI Bus definition */
    Scope(\_SB) {
        Device(PCI0) {
            Name (_HID, EisaId ("PNP0A03"))
            Name (_ADR, 0x00)
            Name (_UID, 1)
            Name(_PRT, Package() {
#define prt_slot(nr, lnk0, lnk1, lnk2, lnk3) \
       Package() { nr##ffff, 0, lnk0, 0 }, \
       Package() { nr##ffff, 1, lnk1, 0 }, \
       Package() { nr##ffff, 2, lnk2, 0 }, \
       Package() { nr##ffff, 3, lnk3, 0 }

#define prt_slot0(nr) prt_slot(nr, LNKD, LNKA, LNKB, LNKC)
#define prt_slot1(nr) prt_slot(nr, LNKA, LNKB, LNKC, LNKD)
#define prt_slot2(nr) prt_slot(nr, LNKB, LNKC, LNKD, LNKA)
#define prt_slot3(nr) prt_slot(nr, LNKC, LNKD, LNKA, LNKB)
               prt_slot0(0x0000),
               prt_slot1(0x0001),
               prt_slot2(0x0002),
               prt_slot3(0x0003),
               prt_slot0(0x0004),
               prt_slot1(0x0005),
               prt_slot2(0x0006),
               prt_slot3(0x0007),
               prt_slot0(0x0008),
               /* ★The expansion slots 09h-0Dh are the board's (board_slots.inc — the table pci_irq.c wires and
                * SeaBIOS's $PIR describes), not the swizzle around them.  Until 2026-11-29 this listed the swizzle
                * here too: an ACPI OS (Linux) steered the NE2000 in slot 0Ah pin A to LNKB while it asserts PIRQC
                * — eth0 got no interrupt («NETDEV WATCHDOG: transmit queue 0 timed out»); Win98 reads $PIR. */
#define LNK_0 LNKA
#define LNK_1 LNKB
#define LNK_2 LNKC
#define LNK_3 LNKD
#define OSA_BOARD_SLOT(dev_, nr_, a_, b_, c_, d_) prt_slot(dev_, LNK_##a_, LNK_##b_, LNK_##c_, LNK_##d_),
#include "../pci/board_slots.inc"
#undef OSA_BOARD_SLOT
               prt_slot2(0x000e),
               prt_slot3(0x000f),
               prt_slot0(0x0010),
               prt_slot1(0x0011),
               prt_slot2(0x0012),
               prt_slot3(0x0013),
               prt_slot0(0x0014),
               prt_slot1(0x0015),
               prt_slot2(0x0016),
               prt_slot3(0x0017),
               prt_slot0(0x0018),
               prt_slot1(0x0019),
               prt_slot2(0x001a),
               prt_slot3(0x001b),
               prt_slot0(0x001c),
               prt_slot1(0x001d),
               prt_slot2(0x001e),
               prt_slot3(0x001f),
            })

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
        }
    }

    Scope(\_SB.PCI0) {
        Device (VGA) {
                 Name (_ADR, 0x00020000)
                 Method (_S1D, 0, NotSerialized) { Return (0x00) }
                 Method (_S2D, 0, NotSerialized) { Return (0x00) }
                 Method (_S3D, 0, NotSerialized) { Return (0x00) }
        }

        /* PIIX3 ISA bridge */
        Device (ISA) {
            Name (_ADR, 0x00010000)

            /* PIIX PCI to ISA irq remapping */
            OperationRegion (P40C, PCI_Config, 0x60, 0x04)

            /* Real-time clock */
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
                Method (_CRS, 0, NotSerialized)
                {
                    Name (TMP, ResourceTemplate ()
                    {
                        IO (Decode16, 0x0060, 0x0060, 0x01, 0x01)
                        IO (Decode16, 0x0064, 0x0064, 0x01, 0x01)
                        IRQNoFlags () {1}
                    })
                    Return (TMP)
                }
            }

            /* PS/2 mouse */
            Device (MOU)
            {
                Name (_HID, EisaId ("PNP0F13"))
                Method (_STA, 0, NotSerialized) { Return (0x0f) }
                Method (_CRS, 0, NotSerialized)
                {
                    Name (TMP, ResourceTemplate ()
                    {
                         IRQNoFlags () {12}
                    })
                    Return (TMP)
                }
            }

            /* Floppy controller */
            Device (FDC0)
            {
                Name (_HID, EisaId ("PNP0700"))
                Method (_STA, 0, NotSerialized) { Return (0x0F) }
                Method (_CRS, 0, NotSerialized)
                {
                    Name (BUF0, ResourceTemplate ()
                    {
                        IO (Decode16, 0x03F2, 0x03F2, 0x00, 0x04)
                        IO (Decode16, 0x03F7, 0x03F7, 0x00, 0x01)
                        IRQNoFlags () {6}
                        DMA (Compatibility, NotBusMaster, Transfer8) {2}
                    })
                    Return (BUF0)
                }
            }

            /* Parallel port — gated on PX13 DRSA decode bit; we don't
             * drive the bit, so _STA returns 0 (disabled) which matches
             * our LPT non-emulation. */
            Device (LPT)
            {
                Name (_HID, EisaId ("PNP0400"))
                Method (_STA, 0, NotSerialized)
                {
                    Store (\_SB.PCI0.PX13.DRSA, Local0)
                    And (Local0, 0x80000000, Local0)
                    If (LEqual (Local0, 0)) { Return (0x00) }
                    Else { Return (0x0F) }
                }
                Method (_CRS, 0, NotSerialized)
                {
                    Name (BUF0, ResourceTemplate ()
                    {
                        IO (Decode16, 0x0378, 0x0378, 0x08, 0x08)
                        IRQNoFlags () {7}
                    })
                    Return (BUF0)
                }
            }

            /* Serial Ports — same gating as LPT, return disabled. */
            Device (COM1)
            {
                Name (_HID, EisaId ("PNP0501"))
                Name (_UID, 0x01)
                Method (_STA, 0, NotSerialized)
                {
                    Store (\_SB.PCI0.PX13.DRSC, Local0)
                    And (Local0, 0x08000000, Local0)
                    If (LEqual (Local0, 0)) { Return (0x00) }
                    Else { Return (0x0F) }
                }
                Method (_CRS, 0, NotSerialized)
                {
                    Name (BUF0, ResourceTemplate ()
                    {
                        IO (Decode16, 0x03F8, 0x03F8, 0x00, 0x08)
                        IRQNoFlags () {4}
                    })
                    Return (BUF0)
                }
            }

            Device (COM2)
            {
                Name (_HID, EisaId ("PNP0501"))
                Name (_UID, 0x02)
                Method (_STA, 0, NotSerialized)
                {
                    Store (\_SB.PCI0.PX13.DRSC, Local0)
                    And (Local0, 0x80000000, Local0)
                    If (LEqual (Local0, 0)) { Return (0x00) }
                    Else { Return (0x0F) }
                }
                Method (_CRS, 0, NotSerialized)
                {
                    Name (BUF0, ResourceTemplate ()
                    {
                        IO (Decode16, 0x02F8, 0x02F8, 0x00, 0x08)
                        IRQNoFlags () {3}
                    })
                    Return (BUF0)
                }
            }
        }

        /* PIIX4 PM */
        Device (PX13) {
            Name (_ADR, 0x00010003)

            OperationRegion (P13C, PCI_Config, 0x5c, 0x24)
            Field (P13C, DWordAcc, NoLock, Preserve)
            {
                DRSA, 32,
                DRSB, 32,
                DRSC, 32,
                DRSE, 32,
                DRSF, 32,
                DRSG, 32,
                DRSH, 32,
                DRSI, 32,
                DRSJ, 32
            }
        }
    }

    /* PCI IRQs */
    Scope(\_SB) {
         Field (\_SB.PCI0.ISA.P40C, ByteAcc, NoLock, Preserve)
         {
             PRQ0,   8,
             PRQ1,   8,
             PRQ2,   8,
             PRQ3,   8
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
    }

    /*
     * Sleep type codes — must match piix4_acpi.c SLP_TYP decoding:
     *   SLP_TYP=1 → pm_s3_enter (S3, suspend-to-RAM)
     *   SLP_TYP=2 → pm_s4_enter (S4, hibernate to snapshot slot)
     *   SLP_TYP=0 → host_power_off (S5)
     */
    Name (\_S3, Package (0x04) { 0x01, 0x01, Zero, Zero })
    Name (\_S4, Package (0x04) { 0x02, 0x02, Zero, Zero })
    Name (\_S5, Package (0x04) { Zero, Zero, Zero, Zero })

    /*
     * _PTS (Prepare To Sleep) — OS calls this before issuing SLP_EN
     * with the sleep-state number as Arg0 (1..5).  We don't have any
     * per-device save/quiesce to do beyond what the host-side
     * pm_s3_enter / pm_s4_enter already handle, so the stub is a
     * no-op.  Presence matters: NT-class OSes look for this method
     * and a few drivers expect the call.  Surface check for the
     * catalog claim.
     */
    Method (\_PTS, 1, NotSerialized) {}

    /*
     * _WAK (System Wake) — OS calls this on resume with Arg0 = the
     * sleep state we woke from.  Returns Package (2):
     *   [0] = status (0 = success)
     *   [1] = wake source flags (0 = unspecified)
     */
    Method (\_WAK, 1, NotSerialized) {
        Return (Package (0x02) { Zero, Zero })
    }
}
