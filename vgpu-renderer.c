#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "vgpu-executor.h"
#include "vgpu-renderer.h"

enum slot_state { IDLE, READY, RUNNING, DONE };

struct vgpu_renderer {
    struct vgpu_executor *executor;
    pthread_mutex_t mutex;
    pthread_cond_t changed;
    enum slot_state state;
    struct renderer_request *request;
    bool stopped, canceled, attached, detached, shutdown_done, lost;
};

struct vgpu_renderer *vgpu_renderer_create(struct vgpu_gl_domain *d)
{
    if (!d)
        return NULL;
    struct vgpu_renderer *r = calloc(1, sizeof(*r));
    if (!r)
        return NULL;
    if (pthread_mutex_init(&r->mutex, NULL))
        goto fail;
    pthread_condattr_t attr;
    if (pthread_condattr_init(&attr))
        goto destroy_mutex;
    int cond_error = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    if (!cond_error)
        cond_error = pthread_cond_init(&r->changed, &attr);
    pthread_condattr_destroy(&attr);
    if (cond_error)
        goto destroy_mutex;

    r->executor = vgpu_executor_create(d);
    if (r->executor)
        return r;

    pthread_cond_destroy(&r->changed);
destroy_mutex:
    pthread_mutex_destroy(&r->mutex);
fail:
    free(r);
    return NULL;
}

static bool renderer_call(struct vgpu_renderer *r, struct renderer_request *c)
{
    pthread_mutex_lock(&r->mutex);
    assert(r->state == IDLE && !r->detached);
    r->attached = true;
    c->status = 0;
    memset(&c->result, 0, sizeof(c->result));
    if (c->kind != REQUEST_SHUTDOWN && (r->stopped || r->shutdown_done)) {
        c->status = ECANCELED;
        pthread_mutex_unlock(&r->mutex);
        return false;
    }
    if (r->shutdown_done) {
        bool ok = !r->lost;
        pthread_mutex_unlock(&r->mutex);
        return ok;
    }
    r->request = c;
    r->canceled = false;
    r->state = READY;
    pthread_cond_broadcast(&r->changed);
    /* Stop can complete READY, but never release RUNNING's operand ownership.
     * Main stays alive through final SHUTDOWN and client_detached, so no stop
     * predicate may make this wait return while an external call still runs. */
    while (r->state != DONE)
        pthread_cond_wait(&r->changed, &r->mutex);
    bool ok = !r->canceled;
    if (ok && c->kind == REQUEST_SHUTDOWN)
        r->shutdown_done = true;
    ok = ok && !r->lost;
    r->request = NULL;
    r->state = IDLE;
    pthread_cond_broadcast(&r->changed);
    pthread_mutex_unlock(&r->mutex);
    return ok;
}

static int renderer_status(struct vgpu_renderer *r, struct renderer_request *c)
{
    return renderer_call(r, c) ? c->status : ECANCELED;
}

int vgpu_renderer_context_create(struct vgpu_renderer *r,
                                 struct vgpu_context_id context,
                                 const char *name,
                                 uint32_t length)
{
    struct renderer_request c = {
        .kind = REQUEST_CONTEXT_CREATE,
        .args.context_create = {.context = context, .length = length},
    };
    if (length > sizeof(c.args.context_create.name))
        return EINVAL;
    if (length)
        memcpy(c.args.context_create.name, name, length);
    return renderer_status(r, &c);
}

int vgpu_renderer_context_destroy(struct vgpu_renderer *r,
                                  struct vgpu_context_id context)
{
    struct renderer_request c = {
        .kind = REQUEST_CONTEXT_DESTROY,
        .args.context_destroy = context,
    };
    return renderer_status(r, &c);
}

int vgpu_renderer_context_attach(struct vgpu_renderer *r,
                                 struct vgpu_context_id context,
                                 struct vgpu_resource_id resource)
{
    struct renderer_request c = {
        .kind = REQUEST_CONTEXT_ATTACH,
        .args.context_attach = {.context = context, .resource = resource},
    };
    return renderer_status(r, &c);
}

int vgpu_renderer_context_detach(struct vgpu_renderer *r,
                                 struct vgpu_context_id context,
                                 struct vgpu_resource_id resource)
{
    struct renderer_request c = {
        .kind = REQUEST_CONTEXT_DETACH,
        .args.context_detach = {.context = context, .resource = resource},
    };
    return renderer_status(r, &c);
}

int vgpu_renderer_resource_create(
    struct vgpu_renderer *r,
    struct vgpu_resource_id resource,
    const struct vgpu_renderer_resource_args *args,
    uint32_t *base_stride)
{
    struct renderer_request c = {
        .kind = REQUEST_RESOURCE_CREATE,
        .args.resource_create = {.resource = resource, .args = *args},
    };
    int rc = renderer_status(r, &c);
    *base_stride = c.result.base_stride;
    return rc;
}

int vgpu_renderer_resource_unref(struct vgpu_renderer *r,
                                 struct vgpu_resource_id resource)
{
    struct renderer_request c = {
        .kind = REQUEST_RESOURCE_UNREF,
        .args.resource_unref = resource,
    };
    return renderer_status(r, &c);
}

int vgpu_renderer_attach_backing(struct vgpu_renderer *r,
                                 struct vgpu_resource_id resource,
                                 struct vgpu_renderer_backing *backing)
{
    struct renderer_request c = {
        .kind = REQUEST_ATTACH_BACKING,
        .args.attach_backing = {.resource = resource, .backing = backing},
    };
    return renderer_status(r, &c);
}

int vgpu_renderer_detach_backing(struct vgpu_renderer *r,
                                 struct vgpu_resource_id resource)
{
    struct renderer_request c = {
        .kind = REQUEST_DETACH_BACKING,
        .args.detach_backing = resource,
    };
    return renderer_status(r, &c);
}

int vgpu_renderer_submit(struct vgpu_renderer *r,
                         struct vgpu_context_id context,
                         struct vgpu_renderer_commands *commands,
                         struct vgpu_renderer_fence_result *fence)
{
    struct renderer_request c = {
        .kind = REQUEST_SUBMIT,
        .args.submit = {.context = context,
                        .commands = commands,
                        .fenced = fence != NULL},
    };
    int rc = renderer_status(r, &c);
    if (fence)
        *fence = c.result.fence;
    return rc;
}

int vgpu_renderer_transfer_write(struct vgpu_renderer *r,
                                 struct vgpu_resource_id resource,
                                 struct vgpu_context_id context,
                                 const struct vgpu_renderer_transfer *transfer,
                                 struct vgpu_renderer_backing *backing)
{
    struct renderer_request c = {
        .kind = REQUEST_TRANSFER_WRITE,
        .args.transfer_write =
            {
                .resource = resource,
                .context = context,
                .transfer = *transfer,
                .backing = backing,
            },
    };
    return renderer_status(r, &c);
}

int vgpu_renderer_transfer_read(struct vgpu_renderer *r,
                                struct vgpu_resource_id resource,
                                struct vgpu_context_id context,
                                const struct vgpu_renderer_transfer *transfer,
                                struct vgpu_renderer_backing *backing)
{
    struct renderer_request c = {
        .kind = REQUEST_TRANSFER_READ,
        .args.transfer_read =
            {
                .resource = resource,
                .context = context,
                .transfer = *transfer,
                .backing = backing,
            },
    };
    return renderer_status(r, &c);
}

int vgpu_renderer_fence(struct vgpu_renderer *r, uint32_t *native_fence)
{
    struct renderer_request c = {.kind = REQUEST_FENCE};
    int rc = renderer_status(r, &c);
    *native_fence = c.result.fence.id;
    return rc;
}

int vgpu_renderer_snapshot(struct vgpu_renderer *r,
                           struct vgpu_resource_id resource,
                           const struct vgpu_renderer_snapshot *snapshot,
                           struct vgpu_gpu_image **image)
{
    struct renderer_request c = {
        .kind = REQUEST_SNAPSHOT,
        .args.snapshot = {.resource = resource, .snapshot = *snapshot},
    };
    int rc = renderer_status(r, &c);
    *image = c.result.image;
    return rc;
}

bool vgpu_renderer_poll(struct vgpu_renderer *r, uint32_t *watermark)
{
    struct renderer_request c = {.kind = REQUEST_POLL};
    bool ok = renderer_call(r, &c);
    *watermark = c.result.watermark;
    return ok;
}

bool vgpu_renderer_reset(struct vgpu_renderer *r)
{
    struct renderer_request c = {.kind = REQUEST_RESET};
    return renderer_call(r, &c);
}

bool vgpu_renderer_shutdown(struct vgpu_renderer *r)
{
    struct renderer_request c = {.kind = REQUEST_SHUTDOWN};
    return renderer_call(r, &c);
}

void vgpu_renderer_request_stop(struct vgpu_renderer *r)
{
    pthread_mutex_lock(&r->mutex);
    r->stopped = true;
    if (r->state == READY && r->request->kind != REQUEST_SHUTDOWN) {
        r->canceled = true;
        r->request->status = ECANCELED;
        r->state = DONE;
    }
    pthread_cond_broadcast(&r->changed);
    pthread_mutex_unlock(&r->mutex);
}

bool vgpu_renderer_service(struct vgpu_renderer *r)
{
    pthread_mutex_lock(&r->mutex);
    if (r->state == IDLE && !r->detached) {
        struct timespec until;
        clock_gettime(CLOCK_MONOTONIC, &until);
        until.tv_nsec += 1000000;
        if (until.tv_nsec >= 1000000000) {
            until.tv_sec++;
            until.tv_nsec -= 1000000000;
        }
        /* Publication wakes this same condition immediately. READY and DONE
         * never incur an idle delay, and all external APIs run unlocked. */
        pthread_cond_timedwait(&r->changed, &r->mutex, &until);
    }
    bool ok = !r->lost;
    if (r->state != READY) {
        pthread_mutex_unlock(&r->mutex);
        return ok;
    }
    struct renderer_request *request = r->request;
    r->state = RUNNING;
    pthread_mutex_unlock(&r->mutex);

    /* After context loss, still acknowledge the slot so SHUTDOWN can
     * report the retained borrow and let the client detach. */
    if (ok)
        ok = vgpu_executor_run(r->executor, request);

    pthread_mutex_lock(&r->mutex);
    r->lost = !ok;
    r->state = DONE;
    pthread_cond_broadcast(&r->changed);
    pthread_mutex_unlock(&r->mutex);
    return ok;
}

void vgpu_renderer_client_detached(struct vgpu_renderer *r)
{
    pthread_mutex_lock(&r->mutex);
    assert(r->shutdown_done && r->state == IDLE);
    r->detached = true;
    pthread_cond_broadcast(&r->changed);
    pthread_mutex_unlock(&r->mutex);
}

bool vgpu_renderer_client_done(struct vgpu_renderer *r)
{
    pthread_mutex_lock(&r->mutex);
    bool done = r->detached && r->shutdown_done && r->state == IDLE;
    pthread_mutex_unlock(&r->mutex);
    return done;
}

void vgpu_renderer_destroy(struct vgpu_renderer *r)
{
    if (!r)
        return;
    /* Main calls this only before pthread_create or after join. Never enqueue
     * SHUTDOWN here: no client exists to consume its DONE during init unwind.
     * A live client must instead have acknowledged cleanup before detaching. */
    assert(r->state == IDLE &&
           (!r->attached || (r->detached && r->shutdown_done)));
    /* On terminal GL loss VirGL still retains its executor cookie and
     * backing until process exit. It never borrows the handoff object. */
    if (!r->lost)
        vgpu_executor_destroy(r->executor);
    pthread_cond_destroy(&r->changed);
    pthread_mutex_destroy(&r->mutex);
    free(r);
}

uint32_t vgpu_renderer_capset_count(const struct vgpu_renderer *r)
{
    return r ? vgpu_executor_capset_count(r->executor) : 0;
}

bool vgpu_renderer_capset_info(const struct vgpu_renderer *r,
                               uint32_t index,
                               uint32_t *id,
                               uint32_t *version,
                               uint32_t *size)
{
    return r &&
           vgpu_executor_capset_info(r->executor, index, id, version, size);
}

bool vgpu_renderer_copy_capset(const struct vgpu_renderer *r,
                               uint32_t id,
                               uint32_t version,
                               void *dst,
                               size_t len)
{
    return r && vgpu_executor_copy_capset(r->executor, id, version, dst, len);
}
