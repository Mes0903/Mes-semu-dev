#include <epoxy/gl.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <virglrenderer.h>

#include "vgpu-executor.h"
#include "vgpu-frame.h"
#include "vgpu-gl.h"
#include "vgpu-renderer-inputs.h"

/* Public transfer ABI forward-declares this wire-shaped library type but does
 * not install virgl_hw.h. Layout from the supported VirGL 1.2 API. */
struct virgl_box {
    uint32_t x, y, z, w, h, d;
};

/* Cache rows are owned by the runtime, filled before thread publication, and
 * immutable until destroy; version zero gets its own real library snapshot. */
struct renderer_capset {
    uint32_t id, version, size;
    unsigned char **bytes;
};

struct vgpu_executor {
    struct vgpu_gl_domain *domain;
    struct virgl_renderer_callbacks callbacks;
    /* Callback-maintained exact renderer context, including query contexts.
     * The winsys orders switches without replaying foreign object bindings. */
    struct vgpu_gl_context *current;
    struct renderer_capset caps[2];
    uint32_t completion_watermark;
    uint32_t next_fence, guest_fence, service_fence;
    uint64_t next_service_ns;
    bool initialized;
};

static virgl_renderer_gl_context create_context(
    void *cookie,
    int scanout,
    struct virgl_renderer_gl_ctx_param *param)
{
    struct vgpu_executor *r = cookie;
    (void) scanout;
    /* VirGL 1.2 supplies v2 params, including shared=false during its probes
     * and HOST creation. Every accepted context still shares our single root;
     * a compatibility profile cannot be silently replaced by a core profile. */
    if (param->version < 1 || param->version > 2 ||
        (param->version >= 2 && param->compat_ctx))
        return NULL;
    return vgpu_gl_context_create(r->domain, param->major_ver,
                                  param->minor_ver);
}

static void destroy_context(void *cookie, virgl_renderer_gl_context ctx)
{
    struct vgpu_executor *r = cookie;
    if (r->current == ctx)
        r->current = NULL;
    vgpu_gl_context_destroy(r->domain, ctx);
}

static int make_current(void *cookie,
                        int scanout,
                        virgl_renderer_gl_context ctx)
{
    struct vgpu_executor *r = cookie;
    (void) scanout;
    int rc = vgpu_gl_context_make_current(r->domain, ctx);
    if (!rc)
        r->current = ctx;
    /* Callback v4 deliberately propagates failure: installed VirGL asserts on
     * lost current contexts. It cannot safely become a recoverable guest OK. */
    return rc;
}

static void write_fence(void *cookie, uint32_t fence)
{
    struct vgpu_executor *r = cookie;
    /* flags=0 keeps callbacks on the parked main executor. Legacy callbacks
     * may merge fences, so this is a cumulative watermark, never an ID event.
     */
    if (fence > r->completion_watermark)
        r->completion_watermark = fence;
    if (r->guest_fence && r->guest_fence <= r->completion_watermark)
        r->guest_fence = 0;
    if (r->service_fence && r->service_fence <= r->completion_watermark)
        r->service_fence = 0;
}

static int create_fence(struct vgpu_executor *r, uint32_t *slot)
{
    if (*slot)
        return EBUSY;
    /* Reserve the last ID for a guest even while a service marker is live.
     * POLL still drains callbacks when no service ID is available. */
    uint32_t limit = slot == &r->service_fence ? INT_MAX - 1 : INT_MAX;
    if (r->next_fence >= limit) {
        /* Let POLL return the old watermark before reusing IDs. */
        if (r->guest_fence || r->service_fence)
            return EOVERFLOW;
        r->next_fence = r->completion_watermark = 0;
    }
    uint32_t id = r->next_fence + 1;
    /* Service already selected the context fenced by this legacy API. */
    int rc = virgl_renderer_create_fence((int) id, 0);
    if (!rc) {
        /* VirGL 1.2 queues no callback on failure. A retry can reuse id. */
        r->next_fence = *slot = id;
        glFlush();
    }
    return rc;
}

static bool cache_caps(struct vgpu_executor *r)
{
    for (uint32_t i = 0; i < ARRAY_SIZE(r->caps); i++) {
        struct renderer_capset *c = &r->caps[i];
        c->id = i + 1; /* virtio VIRGL=1, VIRGL2=2, not Venus/blob caps. */
        virgl_renderer_get_cap_set(c->id, &c->version, &c->size);
        /* The installed 1.2 ABI supports 0..1 and 0..2 respectively. Reject a
         * changed/absent ABI rather than advertise versions we did not cache.
         */
        if (!c->size || c->version > i + 1)
            return false;
        c->bytes = calloc((size_t) c->version + 1, sizeof(*c->bytes));
        if (!c->bytes)
            return false;
        for (uint32_t v = 0; v <= c->version; v++) {
            c->bytes[v] = calloc(1, c->size);
            if (!c->bytes[v])
                return false;
            virgl_renderer_fill_caps(c->id, v, c->bytes[v]);
        }
    }
    return true;
}

struct vgpu_executor *vgpu_executor_create(struct vgpu_gl_domain *d)
{
    if (!d)
        return NULL;
    struct vgpu_executor *r = calloc(1, sizeof(*r));
    if (!r)
        return NULL;
    r->domain = d;
    r->callbacks = (struct virgl_renderer_callbacks) {
        .version = 4,
        .write_fence = write_fence,
        .create_gl_context = create_context,
        .destroy_gl_context = destroy_context,
        .make_current = make_current,
    };
    /* Init retains both pointers. No EGL callback: even flags=0 would select
     * external EGL if get_egl_display were supplied. No worker flags allowed.
     * VirGL 1.2 unwinds its own failed init; only successful init needs
     * cleanup. This is pre-thread execution: nobody can still be using guest
     * backing. */
    if (virgl_renderer_init(r, 0, &r->callbacks))
        goto fail;
    r->initialized = true;
    if (!r->current || !cache_caps(r))
        goto fail;
    return r;
fail:
    vgpu_executor_destroy(r);
    return NULL;
}

static int issue_guest_fence(struct vgpu_executor *r,
                             struct vgpu_renderer_fence_result *fence)
{
    fence->status = create_fence(r, &r->guest_fence);
    if (!fence->status)
        fence->id = r->guest_fence;
    return fence->status;
}

static int execute(struct vgpu_executor *r, struct renderer_request *c)
{
    switch (c->kind) {
    case REQUEST_CONTEXT_CREATE:
        return virgl_renderer_context_create(
            c->args.context_create.context.value, c->args.context_create.length,
            c->args.context_create.name);
    case REQUEST_CONTEXT_DESTROY:
        virgl_renderer_context_destroy(c->args.context_destroy.value);
        return 0;
    case REQUEST_CONTEXT_ATTACH:
        virgl_renderer_ctx_attach_resource(
            c->args.context_attach.context.value,
            c->args.context_attach.resource.value);
        return 0;
    case REQUEST_CONTEXT_DETACH:
        virgl_renderer_ctx_detach_resource(
            c->args.context_detach.context.value,
            c->args.context_detach.resource.value);
        return 0;
    case REQUEST_RESOURCE_CREATE: {
        const struct vgpu_renderer_resource_args *args =
            &c->args.resource_create.args;
        /* The supported VirGL format domain has at most 16 bytes per block;
         * nonbuffer dimensions are additionally checked against host GL caps
         * by VirGL. Keep get_info's uint32 stride multiplication representable
         * even before that host limit. Buffer widths are already byte counts.
         */
        if (args->target && args->width > UINT32_MAX / 16)
            return EINVAL;
        struct virgl_renderer_resource_create_args a = {
            .handle = c->args.resource_create.resource.value,
            .target = args->target,
            .format = args->format,
            .bind = args->bind,
            .width = args->width,
            .height = args->height,
            .depth = args->depth,
            .array_size = args->array_size,
            .last_level = args->last_level,
            .nr_samples = args->nr_samples,
            .flags = args->flags,
        };
        int rc = virgl_renderer_resource_create(&a, NULL, 0);
        if (rc)
            return rc;
        if (!a.target) {
            c->result.base_stride = a.width;
            return 0;
        }
        struct virgl_renderer_resource_info info = {0};
        rc = virgl_renderer_resource_get_info(a.handle, &info);
        if (!rc && info.stride) {
            c->result.base_stride = info.stride;
            return 0;
        }
        virgl_renderer_resource_detach_iov(a.handle, NULL, NULL);
        virgl_renderer_resource_unref(a.handle);
        return rc ? rc : EINVAL;
    }
    case REQUEST_RESOURCE_UNREF:
        /* Queries may retain the pipe resource after its ID is removed.
         * Explicitly revoke its backing before removing the ID. */
        virgl_renderer_resource_detach_iov(c->args.resource_unref.value, NULL,
                                           NULL);
        virgl_renderer_resource_unref(c->args.resource_unref.value);
        return 0;
    case REQUEST_ATTACH_BACKING: {
        struct vgpu_renderer_backing *backing = c->args.attach_backing.backing;
        int rc = virgl_renderer_resource_attach_iov(
            c->args.attach_backing.resource.value, backing->iov,
            backing->count);
        /* Even a library's partial failure must relinquish the array before
         * the parked owner can free it. Protocol disallows replacing backing.
         */
        if (rc)
            virgl_renderer_resource_detach_iov(
                c->args.attach_backing.resource.value, NULL, NULL);
        return rc;
    }
    case REQUEST_DETACH_BACKING:
        virgl_renderer_resource_detach_iov(c->args.detach_backing.value, NULL,
                                           NULL);
        return 0;
    case REQUEST_SUBMIT: {
        int rc = virgl_renderer_submit_cmd(
            c->args.submit.commands->data, c->args.submit.context.value,
            (int) (c->args.submit.commands->size / 4));
        /* A callback can change or lose the current context during submit.
         * The command has taken effect even if we can no longer fence it. */
        if (!rc && c->args.submit.fenced) {
            if (vgpu_gl_domain_failed(r->domain) || !r->current ||
                vgpu_gl_context_make_current(r->domain, r->current))
                c->result.fence.status = EIO;
            else
                issue_guest_fence(r, &c->result.fence);
        }
        return rc;
    }
    case REQUEST_TRANSFER_WRITE:
    case REQUEST_TRANSFER_READ: {
        const struct renderer_transfer_request *t =
            c->kind == REQUEST_TRANSFER_WRITE ? &c->args.transfer_write
                                              : &c->args.transfer_read;
        struct virgl_box box = {
            .x = t->transfer.x,
            .y = t->transfer.y,
            .z = t->transfer.z,
            .w = t->transfer.width,
            .h = t->transfer.height,
            .d = t->transfer.depth,
        };
        if (c->kind == REQUEST_TRANSFER_WRITE)
            return virgl_renderer_transfer_write_iov(
                t->resource.value, t->context.value, t->transfer.level,
                t->transfer.stride, t->transfer.layer_stride, &box,
                t->transfer.offset, t->backing->iov, t->backing->count);
        return virgl_renderer_transfer_read_iov(
            t->resource.value, t->context.value, t->transfer.level,
            t->transfer.stride, t->transfer.layer_stride, &box,
            t->transfer.offset, t->backing->iov, t->backing->count);
    }
    case REQUEST_FENCE:
        return issue_guest_fence(r, &c->result.fence);
    case REQUEST_SNAPSHOT: {
        struct virgl_renderer_resource_info info;
        int rc = virgl_renderer_resource_get_info(
            c->args.snapshot.resource.value, &info);
        if (!rc) {
            const struct vgpu_renderer_snapshot *s = &c->args.snapshot.snapshot;
            /* A successful snapshot restores the caller's context. A
             * detached caller cannot wait for the copy there. */
            if (s->wait_for_copy && !r->current)
                return EIO;
            const struct virtio_gpu_rect crop = {
                s->x,
                s->y,
                s->crop_width,
                s->crop_height,
            };
            rc = vgpu_gl_snapshot(r->domain, s->scanout, s->cursor, info.tex_id,
                                  s->width, s->height, s->format, &crop,
                                  s->y_0_top, &c->result.image);
            /* The restored context waits on the copy context's sync. Only
             * fenced cursor updates need a synchronous completion here.
             * The control queue has its own asynchronous fence timeline. */
            if (c->result.image && s->wait_for_copy)
                glFinish();
        }
        return rc;
    }
    case REQUEST_POLL: {
        int rc = 0;
        /* With flags=0 VirGL retires fences in order, then checks queries.
         * A service marker behind a guest fence cannot advance queries any
         * sooner. Keep polling even when no new marker is needed. */
        if (!r->guest_fence && !r->service_fence) {
            struct timespec t;
            clock_gettime(CLOCK_MONOTONIC, &t);
            uint64_t now = (uint64_t) t.tv_sec * 1000000000 + t.tv_nsec;
            if (now >= r->next_service_ns) {
                r->next_service_ns = now + 1000000;
                rc = create_fence(r, &r->service_fence);
            }
        }
        virgl_renderer_poll();
        c->result.watermark = r->completion_watermark;
        return rc;
    }
    case REQUEST_RESET:
        virgl_renderer_reset();
        r->completion_watermark = 0;
        r->next_fence = r->guest_fence = r->service_fence = 0;
        r->next_service_ns = 0;
        return 0;
    case REQUEST_SHUTDOWN:
        virgl_renderer_cleanup(r);
        r->initialized = false;
        return 0;
    }
    return EOPNOTSUPP;
}

bool vgpu_executor_run(struct vgpu_executor *r,
                       struct renderer_request *request)
{
    /* Presentation restores this context as well; selecting the exact callback
     * context here also covers future graphics consumers. Do not force HOST:
     * poll may finish on a query context, which subsequent native fences need.
     */
    if (vgpu_gl_domain_failed(r->domain) ||
        vgpu_gl_context_make_current(r->domain, r->current))
        return false;
    request->status = execute(r, request);
    return true;
}

void vgpu_executor_destroy(struct vgpu_executor *r)
{
    /* Normally SHUTDOWN has already released VirGL. An initialization
     * failure may require direct cleanup before a client ever attached. */
    if (r->initialized) {
        if (vgpu_gl_domain_failed(r->domain))
            return;
        virgl_renderer_cleanup(r);
    }
    for (uint32_t i = 0; i < ARRAY_SIZE(r->caps); i++) {
        struct renderer_capset *c = &r->caps[i];
        if (c->bytes) {
            for (uint32_t v = 0; v <= c->version; v++)
                free(c->bytes[v]);
            free(c->bytes);
        }
    }
    free(r);
}

uint32_t vgpu_executor_capset_count(const struct vgpu_executor *r)
{
    return r ? ARRAY_SIZE(r->caps) : 0;
}

bool vgpu_executor_capset_info(const struct vgpu_executor *r,
                               uint32_t index,
                               uint32_t *id,
                               uint32_t *version,
                               uint32_t *size)
{
    if (!r || index >= ARRAY_SIZE(r->caps) || !id || !version || !size)
        return false;
    const struct renderer_capset *c = &r->caps[index];
    *id = c->id;
    *version = c->version;
    *size = c->size;
    return true;
}

bool vgpu_executor_copy_capset(const struct vgpu_executor *r,
                               uint32_t id,
                               uint32_t version,
                               void *dst,
                               size_t len)
{
    if (!r || id < 1 || id > ARRAY_SIZE(r->caps) || !dst)
        return false;
    const struct renderer_capset *c = &r->caps[id - 1];
    if (version > c->version || len != c->size)
        return false;
    memcpy(dst, c->bytes[version], len);
    return true;
}
