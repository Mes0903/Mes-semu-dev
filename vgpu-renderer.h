#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/uio.h>

struct vgpu_gl_domain;
struct vgpu_renderer;
struct vgpu_gpu_image;
struct vgpu_renderer_backing;
struct vgpu_renderer_commands;

struct vgpu_context_id {
    uint32_t value;
};

struct vgpu_resource_id {
    uint32_t value;
};

struct vgpu_renderer_resource_args {
    uint32_t target, format, bind, width, height, depth;
    uint32_t array_size, last_level, nr_samples, flags;
};

struct vgpu_renderer_transfer {
    uint32_t level, stride, layer_stride;
    uint32_t x, y, z, width, height, depth;
    uint64_t offset;
};

struct vgpu_renderer_snapshot {
    uint32_t scanout, width, height, format;
    uint32_t x, y, crop_width, crop_height;
    bool cursor, y_0_top;
    bool wait_for_copy; /* Used for fenced cursor updates. */
};

/* The frontend creates and services the renderer on the main thread.
 * One emulator thread calls synchronously; all short-lived input
 * borrows end on return, including cancellation. Integer-returning operations
 * return a native errno (zero on success), or ECANCELED when transport
 * admission is closed. */
struct vgpu_renderer *vgpu_renderer_create(struct vgpu_gl_domain *domain);
/* On false, stop the client and keep servicing through SHUTDOWN. */
bool vgpu_renderer_service(struct vgpu_renderer *renderer);
void vgpu_renderer_request_stop(struct vgpu_renderer *renderer);

int vgpu_renderer_context_create(struct vgpu_renderer *renderer,
                                 struct vgpu_context_id context,
                                 const char *name,
                                 uint32_t length);
int vgpu_renderer_context_destroy(struct vgpu_renderer *renderer,
                                  struct vgpu_context_id context);
int vgpu_renderer_context_attach(struct vgpu_renderer *renderer,
                                 struct vgpu_context_id context,
                                 struct vgpu_resource_id resource);
int vgpu_renderer_context_detach(struct vgpu_renderer *renderer,
                                 struct vgpu_context_id context,
                                 struct vgpu_resource_id resource);
int vgpu_renderer_resource_create(
    struct vgpu_renderer *renderer,
    struct vgpu_resource_id resource,
    const struct vgpu_renderer_resource_args *args,
    uint32_t *base_stride);
int vgpu_renderer_resource_unref(struct vgpu_renderer *renderer,
                                 struct vgpu_resource_id resource);

/* Copies checked host spans into an immutable emulator-owned descriptor object.
 * Guest RAM remains borrowed. A zero-entry object is a valid attachment.
 * Failure returns NULL with errno set to EINVAL or ENOMEM. */
struct vgpu_renderer_backing *vgpu_renderer_backing_create(
    const struct iovec *spans,
    uint32_t count);
size_t vgpu_renderer_backing_size(const struct vgpu_renderer_backing *backing);
void vgpu_renderer_backing_destroy(struct vgpu_renderer_backing *backing);

/* Successful ATTACH lends the backing object and its RAM spans to VirGL beyond
 * this call. The emulator keeps both alive until successful DETACH, UNREF,
 * RESET, or SHUTDOWN acknowledgement. A failed/canceled ATTACH retains nothing;
 * a failed/canceled release leaves the retained borrow intact. */
int vgpu_renderer_attach_backing(struct vgpu_renderer *renderer,
                                 struct vgpu_resource_id resource,
                                 struct vgpu_renderer_backing *backing);
int vgpu_renderer_detach_backing(struct vgpu_renderer *renderer,
                                 struct vgpu_resource_id resource);

/* An owned, eight-byte-aligned command buffer. Creation validates the native
 * dword count; zero bytes are valid. Failure sets errno to EINVAL or ENOMEM.
 * Fill data before SUBMIT; its borrow ends when SUBMIT returns. */
struct vgpu_renderer_commands *vgpu_renderer_commands_create(size_t size);
void *vgpu_renderer_commands_data(struct vgpu_renderer_commands *commands);
void vgpu_renderer_commands_destroy(struct vgpu_renderer_commands *commands);
/* A non-NULL result requests a marker immediately after a successful submit.
 * A marker failure does not undo the submission. Only the marker may be
 * retried. On a submit error no marker is issued and the result is zero. */
struct vgpu_renderer_fence_result {
    int status;
    uint32_t id;
};
int vgpu_renderer_submit(struct vgpu_renderer *renderer,
                         struct vgpu_context_id context,
                         struct vgpu_renderer_commands *commands,
                         struct vgpu_renderer_fence_result *fence);
int vgpu_renderer_transfer_write(struct vgpu_renderer *renderer,
                                 struct vgpu_resource_id resource,
                                 struct vgpu_context_id context,
                                 const struct vgpu_renderer_transfer *transfer,
                                 struct vgpu_renderer_backing *backing);
int vgpu_renderer_transfer_read(struct vgpu_renderer *renderer,
                                struct vgpu_resource_id resource,
                                struct vgpu_context_id context,
                                const struct vgpu_renderer_transfer *transfer,
                                struct vgpu_renderer_backing *backing);
int vgpu_renderer_fence(struct vgpu_renderer *renderer, uint32_t *native_fence);
/* On success the caller owns *image and must transfer or retire it once.
 * Zero with no image means all snapshot slots are busy. Errors leave it NULL.
 */
int vgpu_renderer_snapshot(struct vgpu_renderer *renderer,
                           struct vgpu_resource_id resource,
                           const struct vgpu_renderer_snapshot *snapshot,
                           struct vgpu_gpu_image **image);

/* POLL returns transport acknowledgement, also when a service marker fails;
 * its watermark still reports completed work. */
bool vgpu_renderer_poll(struct vgpu_renderer *renderer, uint32_t *watermark);
bool vgpu_renderer_reset(struct vgpu_renderer *renderer);
/* SHUTDOWN is admissible after stop and idempotent. Always detach afterward.
 * Only success releases backing. On terminal GL loss keep native borrows
 * until process exit. Main services through detach, joins, clears presenters,
 * and destroys the runtime and borrowed domain. */
bool vgpu_renderer_shutdown(struct vgpu_renderer *renderer);
void vgpu_renderer_client_detached(struct vgpu_renderer *renderer);
bool vgpu_renderer_client_done(struct vgpu_renderer *renderer);
void vgpu_renderer_destroy(struct vgpu_renderer *renderer);

/* Immutable pre-thread snapshots. copy accepts every advertised version,
 * including zero, and requires the exact advertised buffer size. */
uint32_t vgpu_renderer_capset_count(const struct vgpu_renderer *renderer);
bool vgpu_renderer_capset_info(const struct vgpu_renderer *renderer,
                               uint32_t index,
                               uint32_t *id,
                               uint32_t *version,
                               uint32_t *size);
bool vgpu_renderer_copy_capset(const struct vgpu_renderer *renderer,
                               uint32_t id,
                               uint32_t version,
                               void *dst,
                               size_t len);
