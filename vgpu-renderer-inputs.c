#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "vgpu-renderer-inputs.h"

struct vgpu_renderer_backing *vgpu_renderer_backing_create(
    const struct iovec *spans,
    uint32_t count)
{
    size_t entries = count ? count : 1;
    if (count > INT_MAX || (count && !spans) ||
        entries > (SIZE_MAX - sizeof(struct vgpu_renderer_backing)) /
                      sizeof(struct iovec)) {
        errno = EINVAL;
        return NULL;
    }
    size_t size = 0;
    for (uint32_t i = 0; i < count; i++) {
        if ((!spans[i].iov_base && spans[i].iov_len) ||
            spans[i].iov_len > UINT32_MAX - size) {
            errno = EINVAL;
            return NULL;
        }
        size += spans[i].iov_len;
    }
    struct vgpu_renderer_backing *backing =
        calloc(1, sizeof(*backing) + entries * sizeof(*backing->iov));
    if (!backing) {
        errno = ENOMEM;
        return NULL;
    }
    backing->size = size;
    backing->count = (int) count;
    if (count)
        memcpy(backing->iov, spans, count * sizeof(*spans));
    return backing;
}

size_t vgpu_renderer_backing_size(const struct vgpu_renderer_backing *backing)
{
    return backing->size;
}

void vgpu_renderer_backing_destroy(struct vgpu_renderer_backing *backing)
{
    free(backing);
}

struct vgpu_renderer_commands *vgpu_renderer_commands_create(size_t size)
{
    if (size % 4 || size / 4 > INT_MAX ||
        size > SIZE_MAX - sizeof(struct vgpu_renderer_commands)) {
        errno = EINVAL;
        return NULL;
    }
    struct vgpu_renderer_commands *commands = malloc(sizeof(*commands) + size);
    if (!commands) {
        errno = ENOMEM;
        return NULL;
    }
    commands->size = size;
    return commands;
}

void *vgpu_renderer_commands_data(struct vgpu_renderer_commands *commands)
{
    return commands->data;
}

void vgpu_renderer_commands_destroy(struct vgpu_renderer_commands *commands)
{
    free(commands);
}
