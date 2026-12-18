#pragma once

#include "vgpu-renderer.h"

/* Private to the constructors and the native executor. The transport
 * forwards these opaque borrows without inspecting their contents. */
struct vgpu_renderer_backing {
    size_t size;
    int count;
    struct iovec iov[];
};

struct vgpu_renderer_commands {
    size_t size;
    _Alignas(8) unsigned char data[];
};
