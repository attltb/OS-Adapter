#ifndef DMA_SPEC_H
#define DMA_SPEC_H

/*
 * Intel 8237A DMA controller port specification.
 *
 * Two cascaded controllers: DMA-1 (8-bit, channels 0-3)
 * and DMA-2 (16-bit, channels 4-7).  Channel 4 is used
 * for the cascade connection between the two controllers.
 *
 * Pure constants only — no functions, no framework dependencies.
 */

/* ================================================================== */
/* DMA-1 (8-bit, channels 0-3) — ports 0x00-0x0F                      */
/* ================================================================== */

/* Address / count registers (pairs per channel, flip-flop byte select) */
#define PORT_DMA1_CH0_ADDR          0x0000
#define PORT_DMA1_CH0_COUNT         0x0001
#define PORT_DMA1_CH1_ADDR          0x0002
#define PORT_DMA1_CH1_COUNT         0x0003
#define PORT_DMA_ADDR_2             0x0004  /* Channel 2 address */
#define PORT_DMA_CNT_2              0x0005  /* Channel 2 count */
#define PORT_DMA1_CH3_ADDR          0x0006
#define PORT_DMA1_CH3_COUNT         0x0007

/* Control registers */
#define PORT_DMA1_STATUS            0x0008  /* Read: status register */
#define PORT_DMA1_CMD               0x0008  /* Write: command register */
#define PORT_DMA1_REQUEST           0x0009  /* Write: request register */
#define PORT_DMA1_MASK_REG          0x000A  /* Write: single mask register */
#define PORT_DMA1_MODE_REG          0x000B  /* Write: mode register */
#define PORT_DMA1_CLEAR_FF_REG      0x000C  /* Write: clear flip-flop */
#define PORT_DMA1_MASTER_CLEAR      0x000D  /* Read: temp; Write: master clear */
#define PORT_DMA1_CLR_MASK          0x000E  /* Write: clear all mask bits */
#define PORT_DMA1_WRITE_ALL_MASK    0x000F  /* Read/Write: all mask bits */

/* ================================================================== */
/* DMA-2 (16-bit, channels 4-7) — ports 0xC0-0xDE (even only)         */
/* ================================================================== */

#define PORT_DMA2_CH4_ADDR          0x00C0
#define PORT_DMA2_CH4_COUNT         0x00C2
#define PORT_DMA2_CH5_ADDR          0x00C4
#define PORT_DMA2_CH5_COUNT         0x00C6
#define PORT_DMA2_CH6_ADDR          0x00C8
#define PORT_DMA2_CH6_COUNT         0x00CA
#define PORT_DMA2_CH7_ADDR          0x00CC
#define PORT_DMA2_CH7_COUNT         0x00CE

#define PORT_DMA2_STATUS            0x00D0  /* Read: status register */
#define PORT_DMA2_CMD               0x00D0  /* Write: command register */
#define PORT_DMA2_REQUEST           0x00D2  /* Write: request register */
#define PORT_DMA2_MASK_REG          0x00D4  /* Write: single mask register */
#define PORT_DMA2_MODE_REG          0x00D6  /* Write: mode register */
#define PORT_DMA2_CLEAR_FF          0x00D8  /* Write: clear flip-flop */
#define PORT_DMA2_MASTER_CLEAR      0x00DA  /* Read: temp; Write: master clear */
#define PORT_DMA2_CLR_MASK          0x00DC  /* Write: clear all mask bits */
#define PORT_DMA2_WRITE_ALL_MASK    0x00DE  /* Read/Write: all mask bits */

/* ================================================================== */
/* Page registers — ports 0x80-0x8F                                    */
/* ================================================================== */

/*
 * Page register mapping (non-obvious order — matches ISA wiring):
 *   0x87 = channel 0     0x8F = channel 4 (refresh)
 *   0x83 = channel 1     0x8B = channel 5
 *   0x81 = channel 2     0x89 = channel 6
 *   0x82 = channel 3     0x8A = channel 7
 *
 * Ports 0x80, 0x84-0x86, 0x88, 0x8C-0x8E are "extra" page registers
 * (read/write but not wired to any DMA channel).
 */
#define PORT_DMA_PAGE_0             0x0087
#define PORT_DMA_PAGE_1             0x0083
#define PORT_DMA_PAGE_2             0x0081
#define PORT_DMA_PAGE_3             0x0082
#define PORT_DMA_PAGE_4             0x008F  /* refresh / cascade */
#define PORT_DMA_PAGE_5             0x008B
#define PORT_DMA_PAGE_6             0x0089
#define PORT_DMA_PAGE_7             0x008A

/* ================================================================== */
/* Mode register bit fields                                            */
/* ================================================================== */

#define DMA_MODE_CHAN_MASK          0x03
#define DMA_MODE_TRANSFER_MASK     0x0C
#define DMA_MODE_TRANSFER_VERIFY   0x00
#define DMA_MODE_TRANSFER_WRITE    0x04  /* I/O → memory */
#define DMA_MODE_TRANSFER_READ     0x08  /* memory → I/O */
#define DMA_MODE_AUTOINIT          0x10
#define DMA_MODE_ADDR_DEC          0x20
#define DMA_MODE_TYPE_MASK         0xC0
#define DMA_MODE_DEMAND            0x00
#define DMA_MODE_SINGLE            0x40
#define DMA_MODE_BLOCK             0x80
#define DMA_MODE_CASCADE           0xC0

#endif /* DMA_SPEC_H */
