#ifndef VIRTIO_GPU_PROTO_H
#define VIRTIO_GPU_PROTO_H
/*
 * virtio_gpu_proto.h — the virtio-gpu wire protocol (VIRTIO 1.x §5.7.6 · Linux include/uapi/linux/virtio_gpu.h),
 * shared by the 2D device (virtio_gpu.c) and the virgl 3D backend (host/virgl.c · §v3).
 */
#include <efi.h>

/* 2D */
#define CMD_GET_DISPLAY_INFO        0x0100
#define CMD_RESOURCE_CREATE_2D      0x0101
#define CMD_RESOURCE_UNREF          0x0102
#define CMD_SET_SCANOUT             0x0103
#define CMD_RESOURCE_FLUSH          0x0104
#define CMD_TRANSFER_TO_HOST_2D     0x0105
#define CMD_RESOURCE_ATTACH_BACKING 0x0106
#define CMD_RESOURCE_DETACH_BACKING 0x0107
#define CMD_GET_CAPSET_INFO         0x0108
#define CMD_GET_CAPSET              0x0109
#define CMD_GET_EDID                0x010A
#define CMD_RESOURCE_ASSIGN_UUID    0x010B
#define CMD_RESOURCE_CREATE_BLOB    0x010C
#define CMD_SET_SCANOUT_BLOB        0x010D
/* 3D (VIRTIO_GPU_F_VIRGL) */
#define CMD_CTX_CREATE              0x0200
#define CMD_CTX_DESTROY             0x0201
#define CMD_CTX_ATTACH_RESOURCE     0x0202
#define CMD_CTX_DETACH_RESOURCE     0x0203
#define CMD_RESOURCE_CREATE_3D      0x0204
#define CMD_TRANSFER_TO_HOST_3D     0x0205
#define CMD_TRANSFER_FROM_HOST_3D   0x0206
#define CMD_SUBMIT_3D               0x0207
#define CMD_RESOURCE_MAP_BLOB       0x0208
#define CMD_RESOURCE_UNMAP_BLOB     0x0209
/* cursor */
#define CMD_UPDATE_CURSOR           0x0300
#define CMD_MOVE_CURSOR             0x0301
/* responses */
#define RESP_OK_NODATA              0x1100
#define RESP_OK_DISPLAY_INFO        0x1101
#define RESP_OK_CAPSET_INFO         0x1102
#define RESP_OK_CAPSET              0x1103
#define RESP_OK_EDID                0x1104
#define RESP_OK_RESOURCE_UUID       0x1105
#define RESP_OK_MAP_INFO            0x1106
#define RESP_ERR_UNSPEC             0x1200
#define RESP_ERR_OUT_OF_MEMORY      0x1201
#define RESP_ERR_INVALID_SCANOUT    0x1202
#define RESP_ERR_INVALID_RESOURCE   0x1203
#define RESP_ERR_INVALID_CONTEXT    0x1204
#define RESP_ERR_INVALID_PARAM      0x1205
#define FLAG_FENCE                  1u
#define FLAG_INFO_RING_IDX          2u   /* VIRTIO_GPU_FLAG_INFO_RING_IDX — hdr.ring_idx is valid (CONTEXT_INIT) */

/* feature bits */
#define F_VIRGL                     0   /* VIRTIO_GPU_F_VIRGL */
#define F_EDID                      1   /* VIRTIO_GPU_F_EDID */
#define F_RESOURCE_UUID             2
#define F_RESOURCE_BLOB             3   /* VIRTIO_GPU_F_RESOURCE_BLOB */
#define F_CONTEXT_INIT              4   /* VIRTIO_GPU_F_CONTEXT_INIT */
#define SHM_ID_HOST_VISIBLE         1   /* VIRTIO_GPU_SHM_ID_HOST_VISIBLE */

#define GPU_CURSOR                  64

typedef struct { UINT32 type, flags; UINT64 fence_id; UINT32 ctx_id; UINT8 ring_idx, pad[3]; } gpu_hdr_t;   /* 24 B */
typedef struct { UINT32 x, y, w, h; } gpu_rect_t;

#endif
