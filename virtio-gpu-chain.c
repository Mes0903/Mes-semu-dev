#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "utils.h"
#include "virtio-gpu-chain.h"

struct vgpu_chain {
    virtio_gpu_state_t *gpu;
    unsigned queue;
    uint64_t epoch;
    uint16_t head, count, writable_start;
    size_t readable_bytes, writable_bytes;
    struct virtq_desc desc[];
};

void *vgpu_chain_map(const struct vgpu_chain *c, uint64_t addr, size_t size)
{
    if (addr > RAM_SIZE || size > RAM_SIZE - addr)
        return NULL;
    return (char *) c->gpu->ram + (size_t) addr;
}

static bool collect(struct vgpu_chain *c)
{
    virtio_gpu_state_t *gpu = c->gpu;
    const virtio_gpu_queue_t *q = &gpu->queues[c->queue];
    c->writable_start = q->QueueNum;
    uint16_t index = c->head;
    do {
        /* A terminating chain of N descriptors cannot repeat an index. A
         * repeated index must cycle, so the QueueNum bound detects all cycles
         * without another allocation or dereferencing an invalid next index. */
        if (index >= q->QueueNum || c->count == q->QueueNum)
            return false;
        void *p =
            vgpu_chain_map(c,
                           (uint64_t) q->QueueDesc * 4 +
                               (uint64_t) index * sizeof(struct virtq_desc),
                           sizeof(struct virtq_desc));
        if (!p)
            return false;
        struct virtq_desc d;
        memcpy(&d, p, sizeof(d));
        if (d.flags & ~(VIRTIO_DESC_F_WRITE | VIRTIO_DESC_F_NEXT) ||
            !vgpu_chain_map(c, d.addr, d.len))
            return false;
        size_t *total;
        if (d.flags & VIRTIO_DESC_F_WRITE) {
            if (c->writable_start == q->QueueNum)
                c->writable_start = c->count;
            total = &c->writable_bytes;
        } else {
            if (c->writable_start != q->QueueNum)
                return false;
            total = &c->readable_bytes;
        }
        if (d.len > SIZE_MAX - *total)
            return false;
        *total += d.len;
        c->desc[c->count++] = d;
        if (!(d.flags & VIRTIO_DESC_F_NEXT))
            break;
        index = d.next;
    } while (true);
    return c->readable_bytes >= sizeof(struct virtio_gpu_ctrl_hdr);
}

struct vgpu_chain *vgpu_chain_open(virtio_gpu_state_t *gpu,
                                   unsigned index,
                                   uint16_t head)
{
    if (index >= ARRAY_SIZE(gpu->queues))
        return NULL;
    const virtio_gpu_queue_t *q = &gpu->queues[index];
    if (!q->QueueNum || q->QueueNum > 1024 || head >= q->QueueNum)
        return NULL;
    struct vgpu_chain *c =
        calloc(1, sizeof(*c) + q->QueueNum * sizeof(*c->desc));
    if (!c)
        return NULL;
    c->gpu = gpu;
    c->queue = index;
    c->head = head;
    const virtio_gpu_data_t *data = gpu->priv;
    c->epoch = data->queue_epochs[index];
    if (!collect(c)) {
        free(c);
        return NULL;
    }
    return c;
}

bool vgpu_chain_current(const struct vgpu_chain *c)
{
    const virtio_gpu_data_t *data = c->gpu->priv;
    return c->gpu->queues[c->queue].ready &&
           c->epoch == data->queue_epochs[c->queue];
}

size_t vgpu_chain_readable(const struct vgpu_chain *c)
{
    return c->readable_bytes;
}

size_t vgpu_chain_writable(const struct vgpu_chain *c)
{
    return c->writable_bytes;
}

static bool copy_next(const struct vgpu_chain *c,
                      bool write,
                      struct vgpu_chain_cursor *cursor,
                      void *bytes,
                      size_t length)
{
    unsigned end = write ? c->count : c->writable_start;
    while (cursor->index < end && length) {
        const struct virtq_desc *d = &c->desc[cursor->index];
        if (cursor->offset >= d->len) {
            cursor->offset -= d->len;
            cursor->index++;
            continue;
        }
        size_t n = d->len - cursor->offset;
        if (n > length)
            n = length;
        void *p = vgpu_chain_map(c, d->addr + cursor->offset, n);
        if (!p)
            return false;
        if (write)
            memcpy(p, bytes, n);
        else
            memcpy(bytes, p, n);
        bytes = (char *) bytes + n;
        length -= n;
        cursor->offset += n;
        if (cursor->offset == d->len) {
            cursor->offset = 0;
            cursor->index++;
        }
    }
    return !length;
}

bool vgpu_chain_read_next(const struct vgpu_chain *c,
                          struct vgpu_chain_cursor *cursor,
                          void *dst,
                          size_t length)
{
    return copy_next(c, false, cursor, dst, length);
}

bool vgpu_chain_read(const struct vgpu_chain *c,
                     size_t offset,
                     void *dst,
                     size_t length)
{
    if (offset > c->readable_bytes || length > c->readable_bytes - offset)
        return false;
    struct vgpu_chain_cursor cursor = {.offset = offset};
    return vgpu_chain_read_next(c, &cursor, dst, length);
}

void vgpu_chain_cancel(struct vgpu_chain **slot)
{
    free(*slot);
    *slot = NULL;
}

bool vgpu_chain_complete(struct vgpu_chain **slot, void *reply, size_t length)
{
    struct vgpu_chain *c = *slot;
    struct vgpu_chain_cursor cursor = {.index = c->writable_start};
    bool ok =
        vgpu_chain_current(c) && length <= UINT32_MAX &&
        length <= c->writable_bytes &&
        (!length || (reply && copy_next(c, true, &cursor, reply, length)));
    if (ok)
        virtio_gpu_complete(c->gpu, c->queue, c->head, length);
    vgpu_chain_cancel(slot);
    return ok;
}
