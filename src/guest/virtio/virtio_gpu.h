#ifndef VIRTIO_GPU_H
#define VIRTIO_GPU_H
/*
 * virtio_gpu.h — the GPU half of virtio-vga (§v2 · docs/device/DESIGN-PARAVIRT-DEVICES.md V2b).
 *
 * The VGA card (vga_device.c, video = virtio_vga) owns the PCI function and attaches this to it: modern-only virtio
 * (1AF4:1050) with the card's VGA MMIO in the first 4 KB of the modern BAR.  2D: resources live in host
 * memory, the guest's backing pages are copied in on TRANSFER_TO_HOST_2D, scanout 0 is shown INSTEAD of the VGA while
 * the driver has a resource on it (QEMU: the VGA comes back when the scanout is disabled).
 * 3D (§v3, the card's `3d = virgl` option): VIRTIO_GPU_F_VIRGL — every resource lives in virglrenderer (host/virgl.h).
 */
#include <efi.h>
#include "guest/mmio.h"
#include "render/surface.h"

struct pci_device;
/* want_3d = Devices ▶ the card's 3D Acceleration (§v3 · VIRTIO_GPU_F_VIRGL when host/virgl.c starts). */
void    virtio_gpu_attach(struct pci_device *pci, mmio_read_fn lo_read, mmio_write_fn lo_write, BOOLEAN want_3d);
/* The guest's picture is the GPU scanout now (vga_frame_dispatch's first arm). */
BOOLEAN virtio_gpu_scanout_on(void);
BOOLEAN virtio_gpu_pointer(INT32 *x, INT32 *y);    /* §mac-ptr */
/* Scanout 0 (+ the cursor) into the guest surface. */
void    virtio_gpu_render(surface_t *dst);
/* The device is reset with the machine (status 0 drops everything — the driver's own reset path). */
#endif
