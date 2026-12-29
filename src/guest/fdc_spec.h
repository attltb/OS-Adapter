#ifndef FDC_SPEC_H
#define FDC_SPEC_H

/*
 * 8272A / 82077AA Floppy Disk Controller hardware register specification.
 *
 * Pure constants only — no functions, no framework dependencies.
 * Include this from both guest device emulation and guest BIOS code.
 */

/* ================================================================== */
/* I/O port base addresses                                             */
/* ================================================================== */

#define FDC_PRIMARY_BASE            0x03F0

#define PORT_FD_BASE                0x03F0
#define PORT_FD_DOR                 0x03F2
#define PORT_FD_STATUS              0x03F4
#define PORT_FD_DATA                0x03F5
#define PORT_FD_DIR                 0x03F7

/* ================================================================== */
/* Register offsets from base (0x3F0)                                  */
/* ================================================================== */

#define FDC_REG_SRA                 0       /* 0x3F0: Status Register A (read) */
#define FDC_REG_SRB                 1       /* 0x3F1: Status Register B (read) */
#define FDC_REG_DOR                 2       /* 0x3F2: Digital Output Register */
#define FDC_REG_TDR                 3       /* 0x3F3: Tape Drive Register */
#define FDC_REG_MSR                 4       /* 0x3F4: Main Status Register (read) */
#define FDC_REG_DSR                 4       /* 0x3F4: Data Rate Select (write) */
#define FDC_REG_FIFO                5       /* 0x3F5: Data (FIFO) */
#define FDC_REG_DIR                 7       /* 0x3F7: Digital Input Register (read) */
#define FDC_REG_CCR                 7       /* 0x3F7: Config Control Register (write) */

/* ================================================================== */
/* Main Status Register bits                                           */
/* ================================================================== */

#define FDC_MSR_RQM                 0x80    /* Request for Master — ready for data */
#define FDC_MSR_DIO                 0x40    /* Data direction: 1=controller->host */
#define FDC_MSR_BUSY                0x10    /* Command in progress */

/* ================================================================== */
/* Digital Output Register bits                                        */
/* ================================================================== */

#define FDC_DOR_RESET               0x04    /* 0=reset, 1=normal */
#define FDC_DOR_DMA                 0x08    /* DMA/IRQ enable */
#define FDC_DOR_MOTA                0x10    /* Motor A enable */

/* ================================================================== */
/* Main Status Register additional bits                                */
/* ================================================================== */

#define FDC_MSR_NDMA                0x20    /* Non-DMA mode */
#define FDC_MSR_ACTA                0x01    /* Drive A seeking */
#define FDC_MSR_ACTB                0x02    /* Drive B seeking */
#define FDC_MSR_ACTC                0x04    /* Drive C seeking */
#define FDC_MSR_ACTD                0x08    /* Drive D seeking */

/* ================================================================== */
/* Status Register 0 bits                                              */
/* ================================================================== */

#define FDC_ST0_IC_MASK             0xC0    /* Interrupt code */
#define FDC_ST0_IC_NORMAL           0x00    /* Normal termination */
#define FDC_ST0_IC_ABNORMAL         0x40    /* Abnormal termination */
#define FDC_ST0_IC_INVALID          0x80    /* Invalid command */
#define FDC_ST0_IC_READY_CHANGE     0xC0    /* Ready signal changed */
#define FDC_ST0_SE                  0x20    /* Seek End */
#define FDC_ST0_EC                  0x10    /* Equipment Check */
#define FDC_ST0_NR                  0x08    /* Not Ready */

/* ================================================================== */
/* Status Register 1 bits                                              */
/* ================================================================== */

#define FDC_ST1_EN                  0x80    /* End of Cylinder */
#define FDC_ST1_DE                  0x20    /* Data Error */
#define FDC_ST1_OR                  0x10    /* Overrun */
#define FDC_ST1_ND                  0x04    /* No Data */
#define FDC_ST1_NW                  0x02    /* Not Writable */
#define FDC_ST1_MA                  0x01    /* Missing Address Mark */

/* ================================================================== */
/* Status Register 2 bits                                              */
/* ================================================================== */

#define FDC_ST2_CM                  0x40    /* Control Mark */
#define FDC_ST2_DD                  0x20    /* Data Error in Data */
#define FDC_ST2_WC                  0x10    /* Wrong Cylinder */
#define FDC_ST2_SN                  0x04    /* Scan Not Satisfied */
#define FDC_ST2_SH                  0x02    /* Scan Equal Hit */
#define FDC_ST2_BC                  0x01    /* Bad Cylinder */

/* ================================================================== */
/* Commands (base opcode, mask with 0x1F for multi-bit commands)       */
/* ================================================================== */

#define FDC_CMD_SPECIFY             0x03    /* Specify (step rate, head load) */
#define FDC_CMD_SENSE_DRIVE_STATUS  0x04    /* Sense Drive Status */
#define FDC_CMD_WRITE               0x05    /* Write Data (MT|MF variants) */
#define FDC_CMD_READ                0x06    /* Read Data (MT|MF|SK variants) */
#define FDC_CMD_RECALIBRATE         0x07    /* Recalibrate (seek to track 0) */
#define FDC_CMD_SENSE_INT           0x08    /* Sense Interrupt Status */
#define FDC_CMD_READ_ID             0x0A    /* Read ID */
#define FDC_CMD_FORMAT_TRACK        0x0D    /* Format Track */
#define FDC_CMD_SEEK                0x0F    /* Seek */
#define FDC_CMD_VERSION             0x10    /* Version */
#define FDC_CMD_PERPENDICULAR       0x12    /* Perpendicular Mode */
#define FDC_CMD_CONFIGURE           0x13    /* Configure */
#define FDC_CMD_LOCK                0x14    /* Lock / Unlock */
#define FDC_CMD_DUMPREG             0x0E    /* Dump Registers */

/* Command byte flag bits (OR'd with base command) */
#define FDC_CMD_MT                  0x80    /* Multi-Track */
#define FDC_CMD_MF                  0x40    /* MFM mode */
#define FDC_CMD_SK                  0x20    /* Skip deleted data */

/* ================================================================== */
/* DMA channel                                                         */
/* ================================================================== */

#define FDC_DMA_CHAN                2       /* ISA DMA channel for floppy */

/* ================================================================== */
/* IRQ                                                                 */
/* ================================================================== */

#define FDC_IRQ                     6       /* IRQ line for floppy */

#endif /* FDC_SPEC_H */
