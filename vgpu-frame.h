#pragma once

#include <stdint.h>
#include "common.h"

/* Image metadata shared by the device, display queue and presenters. Keep
 * MMIO, guest state and the command backend out of frontend translation units.
 */
#define VIRTIO_GPU_MAX_SCANOUTS 16

PACKED(struct virtio_gpu_rect {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
});

enum virtio_gpu_formats {
    VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM = 1,
    VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM = 2,
    VIRTIO_GPU_FORMAT_A8R8G8B8_UNORM = 3,
    VIRTIO_GPU_FORMAT_X8R8G8B8_UNORM = 4,
    VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM = 67,
    VIRTIO_GPU_FORMAT_X8B8G8R8_UNORM = 68,
    VIRTIO_GPU_FORMAT_A8B8G8R8_UNORM = 121,
    VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM = 134
};

#if SEMU_HAS(VIRGL)
/* The queue can drop a snapshot on either thread. Retirement only returns
 * ownership. The graphics thread alone recycles or deletes its storage. */
struct vgpu_gpu_image;
void vgpu_image_retire(struct vgpu_gpu_image *image);
#endif
