#pragma once

#include "virtio-gpu.h"

/* Emulator thread only. A chain owns a copy of the descriptor metadata.
 * The guest storage is borrowed until completion or cancellation. */
struct vgpu_chain;
struct vgpu_chain_cursor {
    unsigned index;
    size_t offset;
};

struct vgpu_chain *vgpu_chain_open(virtio_gpu_state_t *gpu,
                                   unsigned index,
                                   uint16_t head);
bool vgpu_chain_current(const struct vgpu_chain *chain);
size_t vgpu_chain_readable(const struct vgpu_chain *chain);
size_t vgpu_chain_writable(const struct vgpu_chain *chain);
bool vgpu_chain_read(const struct vgpu_chain *chain,
                     size_t offset,
                     void *dst,
                     size_t length);
/* Stream consecutive fields across descriptor boundaries in one pass. */
bool vgpu_chain_read_next(const struct vgpu_chain *chain,
                          struct vgpu_chain_cursor *cursor,
                          void *dst,
                          size_t length);

/* Validate the guest span named by a backing entry. The guest RAM
 * mapping outlives the chain and remains borrowed by the resource. */
void *vgpu_chain_map(const struct vgpu_chain *chain,
                     uint64_t addr,
                     size_t size);

/* Both operations consume the handle and clear the caller's slot. Only
 * completion may write the reply and publish a used entry. */
void vgpu_chain_cancel(struct vgpu_chain **slot);
bool vgpu_chain_complete(struct vgpu_chain **slot, void *reply, size_t length);
