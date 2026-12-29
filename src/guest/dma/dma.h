#ifndef DMA_H
#define DMA_H

#include <efi.h>

/*
 * Virtual 8237A DMA controller (dual cascaded).
 *
 * Emulates two 8237A controllers:
 *   DMA-1: 8-bit channels 0-3  (ports 0x00-0x0F, page 0x80-0x8F)
 *   DMA-2: 16-bit channels 4-7 (ports 0xC0-0xDE)
 *   Channel 4 is the cascade between DMA-2 → DMA-1.
 *
 * Device interaction:
 *   Peripheral devices (e.g. FDC) call dma_set_drq() to assert a DMA
 *   request.  The DMA controller then calls the registered callback to
 *   transfer data between the device and guest physical memory.
 *
 * Bochs reference: iodev/dma.cc
 * SeaBIOS reference: src/hw/dma.c
 */

/*
 * DMA device callback (8-bit, DMA-1 channels 0-3).
 *
 * Called when the DMA controller services a DRQ.
 *   buf     — buffer for data transfer
 *   maxlen  — maximum bytes to transfer
 *   Returns the number of bytes actually transferred.
 *
 * For write transfers (I/O → memory), the callback fills buf.
 * For read transfers (memory → I/O), the callback consumes from buf.
 */
typedef UINT16 (*dma_callback_fn)(UINT8 *buf, UINT16 maxlen);

/*
 * DMA device callback (16-bit, DMA-2 channels 5-7).
 *
 *   buf     — buffer for data transfer (word-aligned)
 *   maxwords — maximum words to transfer
 *   Returns the number of bytes actually transferred (NOT words).
 */
typedef UINT16 (*dma_callback_fn16)(UINT16 *buf, UINT16 maxwords);

/* Initialize both DMA controllers and register I/O ports. */
void dma_dev_init(void);

/*
 * Register a device on an 8-bit DMA channel (0-3).
 *   read_cb  — called for memory→I/O transfers (DMA read from memory)
 *   write_cb — called for I/O→memory transfers (DMA write to memory)
 * Returns TRUE on success.
 */
BOOLEAN dma_register_channel(UINT8 channel,
                             dma_callback_fn read_cb,
                             dma_callback_fn write_cb);

/*
 * Register a device on a 16-bit DMA channel (5-7).
 *   read_cb  — called for memory→I/O transfers, receives word buffer and word count
 *   write_cb — called for I/O→memory transfers, receives word buffer and word count
 * Returns TRUE on success.
 */
BOOLEAN dma_register_channel16(UINT8 channel,
                               dma_callback_fn16 read_cb,
                               dma_callback_fn16 write_cb);

/* §dma-pace — called with the channel (0-7) before a guest read of that
 * channel's current address/count register, outside the DMA lock.  One hook. */
void dma_set_progress_hook(void (*fn)(UINT8 channel));

/* §dma-want — optional, per registered channel: the most bytes the device's read callback (memory → I/O)
 * will take this service.  The 8237 copies only that much guest memory before calling it (it used to copy
 * the whole remaining count).  The callback's behaviour must not depend on maxlen beyond that bound. */
void dma_set_read_want(UINT8 channel, UINT32 (*fn)(void));

/* Detach the device on a channel (0-3, 5-7) so another registration can take it. */
void dma_unregister_channel(UINT8 channel);

/*
 * Assert or deassert DRQ for a channel.
 * When val=TRUE and the channel is unmasked, the DMA controller
 * immediately services the request (transfers data).
 */
void dma_set_drq(UINT8 channel, BOOLEAN val);

/* Returns TRUE if terminal count was reached on last transfer. */
BOOLEAN dma_get_tc(void);

/* Diagnostic snapshot of an 8237 channel's transfer state (channel 0-7).
 * Lets a device (e.g. SB16) check whether its DMA channel is still mid-
 * transfer / unmasked when it thinks the transfer ended — the desync that
 * leaves the renderer reading stale guest addresses (permanent noise). */
typedef struct {
    UINT16  base_address;
    UINT16  current_address;
    UINT16  base_count;
    UINT16  current_count;   /* 0xFFFF == terminal count reached */
    BOOLEAN masked;
    BOOLEAN autoinit;
    BOOLEAN used;            /* a device is registered on this channel */
} dma_chan_snapshot_t;

void dma_channel_snapshot(UINT8 channel, dma_chan_snapshot_t *out);


/* Audio-diag (Ctrl+Alt+A): full 8237 state blob, and a channel's guest-physical
 * base address + byte length (for dumping the cycled DMA buffer). */
UINT32 dma_copy_state(void *dst, UINT32 cap);
void   dma_channel_phys(UINT8 channel, UINT32 *out_phys, UINT32 *out_len);

#endif /* DMA_H */
