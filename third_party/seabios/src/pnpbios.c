// PNP BIOS calls
//
// Copyright (C) 2008  Kevin O'Connor <kevin@koconnor.net>
//
// This file may be distributed under the terms of the GNU LGPLv3 license.

#include "config.h" // BUILD_BIOS_ADDR
#include "farptr.h" // SET_FARVAR
#include "output.h" // dprintf
#include "std/pnpbios.h" // PNP_SIGNATURE
#include "biosvar.h" // GET_GLOBAL
#include "string.h" // checksum
#include "util.h" // pnp_init

extern struct pnpheader PNPHEADER;
extern char pnp_string[];

#if CONFIG_PNPBIOS
struct pnpheader PNPHEADER __aligned(16) VARFSEG = {
    .signature = PNP_SIGNATURE,
    .version = 0x10,
    .length = sizeof(PNPHEADER),
    .real_cs = SEG_BIOS,
    .prot_base = BUILD_BIOS_ADDR,
    .real_ds = SEG_BIOS,
    .prot_database = BUILD_BIOS_ADDR,
};
#else
// We need a copy of this string in the 0xf000 segment, but we are not
// actually a PnP BIOS, so make sure it is *not* aligned, so OSes will
// not see it if they scan.
char pnp_string[] __aligned(2) VARFSEG = " $PnP";
#endif

/* ── System device nodes (PnP BIOS spec 1.0a §4.2) ─────────────────────────
 *
 * ★Upstream answers FUNCTION_NOT_SUPPORTED to every runtime function but 0x60,
 * and that is a deliberate "we are not really a PnP BIOS".  It costs more than
 * it looks: Windows 95's BIOS enumerator asks function 0x00 for the device-node
 * count, is told "not supported", and therefore creates NO bios-enumerated
 * devices -- including no PCI bus root (PNP0A03).  With no PCI root, PCI.VXD
 * never runs, no device gets a PCI\VEN_xxxx&DEV_yyyy hardware id, and every PCI
 * card falls back to whatever LEGACY detection can guess.
 *
 * Measured 2026-08-21 (OS Adapter, Win95 OSR2 install, BIOS/VBIOS swapped one
 * at a time): with a period Award ROM the Cirrus comes up as "Cirrus Logic 5446
 * PCI" with the CirrusMemMap INF section (and Setup asks for cirrusmm.dll on
 * the CD); with SeaBIOS it comes up as a generic "Cirrus Logic" matched by
 * DETECTCIRRUSDESKTOP, and the multimedia half is never installed.  Swapping
 * the VIDEO bios changed nothing -- the system BIOS was the whole variable, and
 * this stub was the reason.  The guest's own question is in the boot log:
 * "pnp call arg1=0".
 *
 * So: report the PCI bus.  One node is enough to switch PCI enumeration on --
 * the OS reads the cards themselves out of config space once the root exists,
 * which is also why this does not need a node per card. */
struct pnp_dev_node_hdr {
    u16 size;
    u8  handle;
    u32 product_id;      // packed EISA id, little-endian in memory
    u8  type_code[3];    // base / sub / interface  (PCI class-code shaped)
    u16 attributes;
} PACKED;

/* Compressed-ASCII EISA id.  "PNP0A03" -> bytes 41 D0 0A 03. */
#define EISAID(c1, c2, c3, hex)                                        \
    (  (u32)((((c1) - '@') << 2) | (((c2) - '@') >> 3))                \
     | (u32)(((((c2) - '@') & 7) << 5) | ((c3) - '@'))     <<  8       \
     | (u32)(((hex) >> 8) & 0xff)                          << 16       \
     | (u32)((hex) & 0xff)                                 << 24)

/* Resource streams.  Each is a PnP resource-data list ending in END_TAG (0x79)
 * plus a checksum byte; 0 there means "do not verify", which is what real
 * BIOSes emit.  The I/O descriptor is the PCI configuration mechanism-1 window
 * 0xCF8-0xCFF -- the one resource this bus genuinely owns. */
struct pnp_pci_node {
    struct pnp_dev_node_hdr hdr;
    u8 allocated[10];    // 0xCF8 I/O descriptor + END_TAG
    u8 possible[2];      // END_TAG only: nothing here is configurable
    u8 compatible[2];    // END_TAG only: no compatible ids
} PACKED;

#define PNP_NODE_COUNT 1

struct pnp_pci_node PnpNodes[PNP_NODE_COUNT] VARFSEG = {
    {
        .hdr = {
            .size       = sizeof(struct pnp_pci_node),
            .handle     = 0,
            .product_id = EISAID('P','N','P', 0x0A03),
            /* ★NOT a PCI class code.  Measured 2026-08-21: with {06,04,00} here
             * Windows 95 built the hardware id PCI\CC_0604 out of it, matched
             * MACHINE.INF's PCI_BRIDGE_DRV ("PCI Bridge") instead of the
             * *PNP0A03 line ("PCI 버스"), and then had no driver to install.
             * The type code must say "system peripheral, other" so the EISA id
             * is what identifies the node.  08 = system peripheral, 80 = other. */
            .type_code  = { 0x08, 0x80, 0x00 },
            /* 0 = cannot be disabled, cannot be reconfigured.  True for the
             * host's PCI window, and it keeps the OS from trying. */
            .attributes = 0x0000,
        },
        .allocated  = { 0x47, 0x01, 0xF8, 0x0C, 0xF8, 0x0C, 0x01, 0x08,  0x79, 0x00 },
        .possible   = { 0x79, 0x00 },
        .compatible = { 0x79, 0x00 },
    },
};

// 0x00 - Get Number of System Device Nodes
static u16
handle_pnp00(u16 *args)
{
    u16 count_off = args[1], count_seg = args[2];
    u16 size_off  = args[3], size_seg  = args[4];
    /* ★NumberNodes is a WORD, not a byte.  Writing only the low half leaves the
     * caller's high half as whatever was on its stack, so the enumerator reads a
     * huge node count and walks off the end -- measured 2026-08-21: Win95 died
     * with a real-mode startup error before reaching the GUI. */
    SET_FARVAR(count_seg, *(u16 *)(count_off + 0), PNP_NODE_COUNT);
    SET_FARVAR(size_seg,  *(u16 *)(size_off + 0), sizeof(struct pnp_pci_node));
    return 0;
}

// 0x01 - Get System Device Node
static u16
handle_pnp01(u16 *args)
{
    u16 node_off = args[1], node_seg = args[2];
    u16 buf_off  = args[3], buf_seg  = args[4];

    u8 node = GET_FARVAR(node_seg, *(u8 *)(node_off + 0));
    if (node >= PNP_NODE_COUNT)
        return 0x84;   // BAD_PARAMETER

    /* ★Copy byte-by-byte through GET_GLOBAL / SET_FARVAR, NOT memcpy_far with
     * SEG_BIOS as the source.
     *
     * Windows 95 calls this through the PROTECTED-mode entry: measured
     * 2026-08-21, the arguments arrive as node=00d0:0000 buf=00d0:000d
     * ctrl=0001 sel=00c8 -- 0x00D0 and 0x00C8 are SELECTORS, not real-mode
     * segments.  So a literal 0xF000 cannot be loaded as the source segment
     * (there is no such descriptor), and the copy derails the machine; our
     * freeze detector caught it as "garbage-exec (control-flow derail)".
     * GET_GLOBAL reads through %cs, whose base the OS set to the BIOS image for
     * exactly this reason, and SET_FARVAR loads the caller's own selector --
     * both are correct in real AND protected mode. */
    u8 *src = (u8 *)&PnpNodes[node];   /* not const: GET_GLOBAL needs a writable typeof */
    u16 i;
    for (i = 0; i < sizeof(struct pnp_pci_node); i++)
        SET_FARVAR(buf_seg, *(u8 *)(buf_off + i), GET_GLOBAL(src[i]));

    /* Spec: on return the node number holds the NEXT node, or 0xFF at the end.
     * An enumerator that walks with this and never sees 0xFF loops forever. */
    u8 next = (node + 1 < PNP_NODE_COUNT) ? node + 1 : 0xFF;
    SET_FARVAR(node_seg, *(u8 *)(node_off + 0), next);
    return 0;
}

// BBS - Get Version and Installation Check
static u16
handle_pnp60(u16 *args)
{
    u16 version_ptr = args[1];
    u16 version_seg = args[2];
    SET_FARVAR(version_seg, *(u16*)(version_ptr+0), 0x0101);
    return 0;
}

static u16
handle_pnpXX(u16 *args)
{
    return FUNCTION_NOT_SUPPORTED;
}

u16 VISIBLE16
handle_pnp(u16 *args)
{
    if (! CONFIG_PNPBIOS)
        return FUNCTION_NOT_SUPPORTED;

    u16 arg1 = args[0];
    dprintf(DEBUG_HDL_pnp, "pnp call arg1=%x\n", arg1);

    switch (arg1) {
    case 0x00: return handle_pnp00(args);
    case 0x01: return handle_pnp01(args);
    case 0x60: return handle_pnp60(args);
    default:   return handle_pnpXX(args);
    }
}

u16
get_pnp_offset(void)
{
    if (! CONFIG_PNPBIOS)
        return (u32)pnp_string + 1 - BUILD_BIOS_ADDR;
    return (u32)&PNPHEADER - BUILD_BIOS_ADDR;
}

// romlayout.S
extern void entry_pnp_real(void);
extern void entry_pnp_prot(void);

void
pnp_init(void)
{
    if (! CONFIG_PNPBIOS)
        return;

    dprintf(3, "init PNPBIOS table\n");

    PNPHEADER.real_ip = (u32)entry_pnp_real - BUILD_BIOS_ADDR;
    PNPHEADER.prot_ip = (u32)entry_pnp_prot - BUILD_BIOS_ADDR;
    PNPHEADER.checksum -= checksum(&PNPHEADER, sizeof(PNPHEADER));
}
