#pragma once

#include "vgpu-renderer.h"

/* Private handoff between the renderer client and its main-thread executor.
 * The client owns the request until DONE. Only the executor may access its
 * operands during RUNNING. */
struct vgpu_executor;

enum renderer_request_kind {
    REQUEST_CONTEXT_CREATE,
    REQUEST_CONTEXT_DESTROY,
    REQUEST_CONTEXT_ATTACH,
    REQUEST_CONTEXT_DETACH,
    REQUEST_RESOURCE_CREATE,
    REQUEST_RESOURCE_UNREF,
    REQUEST_ATTACH_BACKING,
    REQUEST_DETACH_BACKING,
    REQUEST_SUBMIT,
    REQUEST_TRANSFER_WRITE,
    REQUEST_TRANSFER_READ,
    REQUEST_FENCE,
    REQUEST_SNAPSHOT,
    REQUEST_POLL,
    REQUEST_RESET,
    REQUEST_SHUTDOWN,
};

struct renderer_transfer_request {
    struct vgpu_resource_id resource;
    struct vgpu_context_id context;
    struct vgpu_renderer_transfer transfer;
    struct vgpu_renderer_backing *backing;
};

struct renderer_request {
    enum renderer_request_kind kind;
    union {
        struct {
            struct vgpu_context_id context;
            uint32_t length;
            char name[64];
        } context_create;
        struct vgpu_context_id context_destroy;
        struct {
            struct vgpu_context_id context;
            struct vgpu_resource_id resource;
        } context_attach;
        struct {
            struct vgpu_context_id context;
            struct vgpu_resource_id resource;
        } context_detach;
        struct {
            struct vgpu_resource_id resource;
            struct vgpu_renderer_resource_args args;
        } resource_create;
        struct vgpu_resource_id resource_unref;
        struct {
            struct vgpu_resource_id resource;
            struct vgpu_renderer_backing *backing;
        } attach_backing;
        struct vgpu_resource_id detach_backing;
        struct {
            struct vgpu_context_id context;
            struct vgpu_renderer_commands *commands;
            bool fenced;
        } submit;
        struct renderer_transfer_request transfer_write, transfer_read;
        struct {
            struct vgpu_resource_id resource;
            struct vgpu_renderer_snapshot snapshot;
        } snapshot;
    } args;
    int status;
    union {
        uint32_t base_stride, watermark;
        struct vgpu_renderer_fence_result fence;
        struct vgpu_gpu_image *image;
    } result;
};

/* Main thread only. A true return acknowledges execution even if the
 * operation failed (request->status). A false return means permanent context
 * loss. No further native calls, including cleanup, are then safe. */
struct vgpu_executor *vgpu_executor_create(struct vgpu_gl_domain *domain);
bool vgpu_executor_run(struct vgpu_executor *executor,
                       struct renderer_request *request);
void vgpu_executor_destroy(struct vgpu_executor *executor);

/* Immutable after creation. These reads never enter VirGL. */
uint32_t vgpu_executor_capset_count(const struct vgpu_executor *executor);
bool vgpu_executor_capset_info(const struct vgpu_executor *executor,
                               uint32_t index,
                               uint32_t *id,
                               uint32_t *version,
                               uint32_t *size);
bool vgpu_executor_copy_capset(const struct vgpu_executor *executor,
                               uint32_t id,
                               uint32_t version,
                               void *dst,
                               size_t len);
