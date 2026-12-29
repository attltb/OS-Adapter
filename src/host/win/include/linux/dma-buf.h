/* host/win/include — a stand-in for the Linux header of this name (host/virgl.c §v3d).  No dma-bufs on Windows
 * (사용자 결정 12-06: the scanout is read back), so the blob scanout's CPU mapping is never set and these only compile. */
#pragma once
#include <stdint.h>
struct dma_buf_sync { uint64_t flags; };
#define DMA_BUF_SYNC_READ  (1 << 0)
#define DMA_BUF_SYNC_WRITE (2 << 0)
#define DMA_BUF_SYNC_START (0 << 2)
#define DMA_BUF_SYNC_END   (1 << 2)
#define DMA_BUF_IOCTL_SYNC 0
