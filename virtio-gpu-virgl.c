#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "utils.h"
#include "vgpu-display-bridge.h"
#include "vgpu-renderer.h"
#include "virtio-gpu-chain.h"

#define PRIV(gpu) ((virtio_gpu_data_t *) (gpu)->priv)

enum vgpu_virgl_dispatch {
    VGPU_VIRGL_DONE,
    VGPU_VIRGL_DEFERRED,
    VGPU_VIRGL_INVALID_CHAIN,
    VGPU_VIRGL_FENCE_FAILED,
};

struct vgpu_virgl_resource {
    struct vgpu_resource_id resource_id;
    uint32_t target, format, bind, width, height, depth;
    uint32_t array_size, last_level, nr_samples, flags;
    uint32_t base_stride;
    struct vgpu_renderer_backing *backing;
    struct list_head link;
};

struct vgpu_pending_ctrl {
    struct vgpu_chain *chain;
    /* A command may already own guest memory by the time it succeeds.
     * Keep its header inline so recording success cannot fail allocation. */
    struct virtio_gpu_ctrl_hdr header;
    void *response;
    size_t length;
    struct vgpu_renderer_fence_result marker;
    /* A blocked FLUSH holds the control head, so later commands cannot
     * change or unref the source. Reset cancels before freeing resources. */
    struct vgpu_virgl_resource *flush;
    struct virtio_gpu_rect damage;
    uint32_t next_scanout;
};

struct vgpu_virgl_state {
    struct list_head resources;
    uint32_t *context_ids;
    size_t context_count;
    struct vgpu_renderer *renderer;
    struct vgpu_pending_ctrl pending;
    uint32_t native_guest;
    uint64_t last_poll_ack_ns;
};

static void cancel_pending(struct vgpu_virgl_state *s)
{
    free(s->pending.response);
    vgpu_chain_cancel(&s->pending.chain);
    memset(&s->pending, 0, sizeof(s->pending));
}

void vgpu_virgl_cancel_queue(virtio_gpu_state_t *gpu, unsigned index)
{
    PRIV(gpu)->queue_epochs[index]++;
    if (!index && PRIV(gpu)->virgl)
        cancel_pending(PRIV(gpu)->virgl);
    /* Cancellation drops publication only. The native guest still occupies
     * its credit until retirement or acknowledged device RESET. */
}

bool vgpu_virgl_active(virtio_gpu_state_t *gpu)
{
    return PRIV(gpu)->virgl && PRIV(gpu)->backend == &vgpu_virgl_backend;
}

uint32_t virtio_gpu_virgl_capset_count(virtio_gpu_state_t *gpu)
{
    return PRIV(gpu)->virgl
               ? vgpu_renderer_capset_count(PRIV(gpu)->virgl->renderer)
               : 0;
}

static bool displayable(const struct vgpu_virgl_resource *r)
{
    return r->target == 2 && r->nr_samples <= 1 && r->depth == 1 &&
           r->array_size == 1 && virtio_gpu_valid_2d_format(r->format);
}

static uint32_t native_status(int status)
{
    if (!status)
        return VIRTIO_GPU_RESP_OK_NODATA;
    if (status == ENOMEM || status == -ENOMEM)
        return VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
    if (status == EINVAL || status == -EINVAL)
        return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
    return VIRTIO_GPU_RESP_ERR_UNSPEC;
}

struct snapshot_result {
    uint32_t response;
    bool queued;
};

static struct snapshot_result publish_snapshot(
    virtio_gpu_state_t *gpu,
    struct vgpu_virgl_resource *r,
    uint32_t scanout,
    const struct virtio_gpu_rect *crop,
    const struct virtio_gpu_update_cursor *position)
{
    struct snapshot_result result = {.response = VIRTIO_GPU_RESP_OK_NODATA};
    if (position ? !vgpu_display_is_available()
                 : !vgpu_display_can_publish_primary())
        return result;
    struct vgpu_display_payload *payload = malloc(sizeof(*payload));
    if (!payload) {
        result.response = VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
        return result;
    }
    const struct vgpu_renderer_snapshot snapshot = {
        .scanout = scanout,
        .cursor = position != NULL,
        .width = r->width,
        .height = r->height,
        .format = r->format,
        .x = crop->x,
        .y = crop->y,
        .crop_width = crop->width,
        .crop_height = crop->height,
        .y_0_top = (r->flags & 1) != 0,
        .wait_for_copy =
            position && (position->hdr.flags & VIRTIO_GPU_FLAG_FENCE),
    };
    struct vgpu_gpu_image *image;
    int rc = vgpu_renderer_snapshot(PRIV(gpu)->virgl->renderer, r->resource_id,
                                    &snapshot, &image);
    result.response = native_status(rc);
    if (!image) {
        free(payload);
        return result;
    }
    payload->kind = VGPU_DISPLAY_GPU;
    payload->width = crop->width;
    payload->height = crop->height;
    payload->image = image;
    if (position)
        result.queued = virtio_gpu_update_cursor(gpu, position, payload);
    else
        result.queued = vgpu_display_publish_primary_set(scanout, payload);
    return result;
}

/* A primary snapshot can run out of credits or display queue space. Keep
 * the failed scanout pending until a poll, without replaying earlier ones. */
static bool flush_scanouts(virtio_gpu_state_t *gpu, struct vgpu_pending_ctrl *p)
{
    const struct virtio_gpu_rect *damage = &p->damage;
    uint32_t count = virtio_gpu_scanout_count(gpu);
    for (; p->next_scanout < count; p->next_scanout++) {
        uint32_t i = p->next_scanout;
        const struct virtio_gpu_scanout_info *out = virtio_gpu_scanout(gpu, i);
        if (!out || out->primary_resource_id != p->flush->resource_id.value)
            continue;
        struct virtio_gpu_rect crop = out->src;
        if ((uint64_t) damage->x + damage->width <= crop.x ||
            (uint64_t) crop.x + crop.width <= damage->x ||
            (uint64_t) damage->y + damage->height <= crop.y ||
            (uint64_t) crop.y + crop.height <= damage->y)
            continue;
        struct snapshot_result result =
            publish_snapshot(gpu, p->flush, i, &crop, NULL);
        if (result.response != VIRTIO_GPU_RESP_OK_NODATA) {
            p->header.type = result.response;
            break;
        }
        if (!result.queued && vgpu_display_is_available())
            return false;
    }
    p->flush = NULL;
    return true;
}

/* Keep queries progressing with a shorter interval for a pending FLUSH or
 * fence. Canceling a queue alone does not release a native fence credit. */
static uint64_t poll_deadline_ns(const struct vgpu_virgl_state *s)
{
    const uint64_t interval =
        s->native_guest || s->pending.flush ? 1000000 : 4000000;
    uint64_t ack = s->last_poll_ack_ns;
    if (!ack)
        return 0;
    return ack > UINT64_MAX - interval ? UINT64_MAX : ack + interval;
}

int vgpu_virgl_poll_timeout(virtio_gpu_state_t *gpu,
                            uint64_t now_ns,
                            int timeout)
{
    if (!vgpu_virgl_active(gpu) || !timeout)
        return timeout;
    uint64_t deadline = poll_deadline_ns(PRIV(gpu)->virgl);
    if (now_ns >= deadline)
        return 0;
    /* Round up to poll's millisecond resolution without extending a
     * shorter timeout requested by another device. */
    uint64_t remaining = 1 + (deadline - now_ns - 1) / 1000000;
    int limit = timeout < 0 ? INT_MAX : timeout;
    return remaining < (uint64_t) limit ? (int) remaining : limit;
}

static struct vgpu_virgl_resource *resource(struct vgpu_virgl_state *s,
                                            uint32_t id)
{
    struct vgpu_virgl_resource *r;
    list_for_each_entry (r, &s->resources, link) {
        if (r->resource_id.value == id)
            return r;
    }
    return NULL;
}

static size_t context_index(struct vgpu_virgl_state *s, uint32_t id)
{
    for (size_t i = 0; i < s->context_count; i++) {
        if (s->context_ids[i] == id)
            return i;
    }
    return s->context_count;
}

static void free_backing(struct vgpu_virgl_resource *r)
{
    vgpu_renderer_backing_destroy(r->backing);
    r->backing = NULL;
}

static void clear_resources(struct vgpu_virgl_state *s)
{
    while (!list_empty(&s->resources)) {
        struct vgpu_virgl_resource *r =
            list_first_entry(&s->resources, struct vgpu_virgl_resource, link);
        list_del(&r->link);
        free_backing(r);
        free(r);
    }
    free(s->context_ids);
    s->context_ids = NULL;
    s->context_count = 0;
}

bool virtio_gpu_bind(virtio_gpu_state_t *gpu, struct vgpu_renderer *r)
{
    if (!r || PRIV(gpu)->virgl)
        return false;
    struct vgpu_virgl_state *s = calloc(1, sizeof(*s));
    if (!s)
        return false;
    INIT_LIST_HEAD(&s->resources);
    s->renderer = r;
    PRIV(gpu)->virgl = s;
    return true;
}

static void release_client(virtio_gpu_state_t *gpu)
{
    struct vgpu_virgl_state *s = PRIV(gpu)->virgl;
    if (!s)
        return;
    cancel_pending(s);
    clear_resources(s);
    free(s);
    PRIV(gpu)->virgl = NULL;
}

static bool virtio_gpu_virgl_reset(virtio_gpu_state_t *gpu)
{
    struct vgpu_virgl_state *s = PRIV(gpu)->virgl;
    if (!s)
        return true;
    if (!vgpu_renderer_reset(s->renderer))
        return false;
    cancel_pending(s);
    s->native_guest = 0;
    s->last_poll_ack_ns = 0;
    PRIV(gpu)->queue_epochs[0]++;
    PRIV(gpu)->queue_epochs[1]++;
    clear_resources(s);

    return true;
}

static uint32_t attach(const struct vgpu_chain *chain,
                       struct vgpu_virgl_state *s,
                       struct vgpu_virgl_resource *r,
                       uint32_t count)
{
    size_t size;
    if (r->backing || count > INT_MAX ||
        __builtin_mul_overflow((size_t) count,
                               sizeof(struct virtio_gpu_mem_entry), &size) ||
        sizeof(struct virtio_gpu_res_attach_backing) >
            vgpu_chain_readable(chain) ||
        size > vgpu_chain_readable(chain) -
                   sizeof(struct virtio_gpu_res_attach_backing))
        return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
    size_t iov_size;
    if (__builtin_mul_overflow((size_t) count, sizeof(struct iovec), &iov_size))
        return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
    struct iovec *iov = count ? malloc(iov_size) : NULL;
    if (count && !iov)
        return VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
    struct vgpu_chain_cursor cursor = {
        .offset = sizeof(struct virtio_gpu_res_attach_backing)};
    for (uint32_t i = 0; i < count; i++) {
        struct virtio_gpu_mem_entry entry;
        if (!vgpu_chain_read_next(chain, &cursor, &entry, sizeof(entry))) {
            free(iov);
            return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        }
        void *p = vgpu_chain_map(chain, entry.addr, entry.length);
        if (!p) {
            free(iov);
            return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        }
        iov[i] = (struct iovec) {.iov_base = p, .iov_len = entry.length};
    }
    struct vgpu_renderer_backing *backing =
        vgpu_renderer_backing_create(iov, count);
    int status = backing ? 0 : errno;
    free(iov);
    if (!backing)
        return native_status(status);
    uint32_t reply = native_status(
        vgpu_renderer_attach_backing(s->renderer, r->resource_id, backing));
    if (reply == VIRTIO_GPU_RESP_OK_NODATA)
        r->backing = backing;
    else
        vgpu_renderer_backing_destroy(backing);
    return reply;
}

static bool valid_transfer(const struct vgpu_virgl_resource *r,
                           const struct vgpu_renderer_transfer *transfer)
{
    uint32_t level = transfer->level;
    if (!r->backing || level > r->last_level || level >= 32 ||
        r->nr_samples > 1 ||
        transfer->offset > vgpu_renderer_backing_size(r->backing))
        return false;
    uint32_t w = r->width >> level, h = r->height >> level;
    uint32_t d = r->target == 3 ? r->depth >> level : r->array_size;
    if (!w)
        w = 1;
    if (!h)
        h = 1;
    if (!d)
        d = 1;
    if (transfer->x > w || transfer->width > w - transfer->x ||
        transfer->y > h || transfer->height > h - transfer->y ||
        transfer->z > d || transfer->depth > d - transfer->z ||
        transfer->x > INT_MAX || transfer->y > INT_MAX ||
        transfer->z > INT_MAX || transfer->width > INT_MAX ||
        transfer->height > INT_MAX || transfer->depth > INT_MAX)
        return false;
    /* VirGL 1.2 narrows its format-specific transfer_size to GLuint. Bound a
     * conservative whole-layer envelope before calling it, using the cached
     * level0 stride to dominate every mip/block layout. This can reject an
     * extreme legal sparse/compressed layout; VirGL still checks the exact
     * footprint/alignment against backing. This is not SUBMIT hardening. */
    uint64_t stride = transfer->stride;
    if (stride < r->base_stride)
        stride = r->base_stride;
    uint64_t layer, size;
    if (!r->base_stride || __builtin_mul_overflow(stride, (uint64_t) h, &layer))
        return false;
    if (layer < transfer->layer_stride)
        layer = transfer->layer_stride;
    uint64_t depth = transfer->depth ? transfer->depth : 1;
    return !__builtin_mul_overflow(depth, layer, &size) && size <= UINT32_MAX;
}

#define READ(type, name)                                            \
    type name;                                                      \
    if (!vgpu_chain_read(chain, 0, &name, sizeof(name))) {          \
        cmd->response_type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER; \
        return;                                                     \
    }
#define REQUIRE_RESOURCE(id)                                          \
    struct vgpu_virgl_resource *r = resource(s, id);                  \
    if (!r) {                                                         \
        cmd->response_type = VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID; \
        return;                                                       \
    }
#define REQUIRE_CONTEXT()                                                    \
    if (!hdr->ctx_id || context_index(s, hdr->ctx_id) == s->context_count) { \
        cmd->response_type = VIRTIO_GPU_RESP_ERR_INVALID_CONTEXT_ID;         \
        return;                                                              \
    }

static void virgl_set_scanout(virtio_gpu_state_t *gpu,
                              struct virtio_gpu_request *cmd)
{
    struct vgpu_virgl_state *s = PRIV(gpu)->virgl;
    const struct vgpu_chain *chain = s->pending.chain;
    READ(struct virtio_gpu_set_scanout, req);
    if (!virtio_gpu_scanout(gpu, req.scanout_id)) {
        cmd->response_type = VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID;
        return;
    }
    if (req.resource_id) {
        REQUIRE_RESOURCE(req.resource_id);
        if (!displayable(r) ||
            !virtio_gpu_rect_fits(r->width, r->height, &req.r)) {
            cmd->response_type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
            return;
        }
    }
    virtio_gpu_set_primary(gpu, &req);
    cmd->response_type = VIRTIO_GPU_RESP_OK_NODATA;
}

static void virgl_resource_flush(virtio_gpu_state_t *gpu,
                                 struct virtio_gpu_request *cmd)
{
    struct vgpu_virgl_state *s = PRIV(gpu)->virgl;
    struct vgpu_pending_ctrl *p = &s->pending;
    const struct vgpu_chain *chain = p->chain;
    READ(struct virtio_gpu_res_flush, req);
    REQUIRE_RESOURCE(req.resource_id);
    if (!virtio_gpu_rect_fits(r->width, r->height, &req.r)) {
        cmd->response_type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        return;
    }
    p->flush = r;
    p->damage = req.r;
    cmd->response_type = VIRTIO_GPU_RESP_OK_NODATA;
}

static void virgl_display_info(virtio_gpu_state_t *gpu,
                               struct virtio_gpu_request *cmd)
{
    const struct virtio_gpu_ctrl_hdr *hdr = cmd->header;
    struct vgpu_pending_ctrl *p = &PRIV(gpu)->virgl->pending;
    const struct vgpu_chain *chain = p->chain;
    /* Preserve protocol-owned display/EDID values and generation. */
    size_t n = hdr->type == VIRTIO_GPU_CMD_GET_EDID
                   ? sizeof(struct virtio_gpu_resp_edid)
                   : sizeof(struct virtio_gpu_resp_disp_info);
    size_t req_size = hdr->type == VIRTIO_GPU_CMD_GET_EDID
                          ? sizeof(struct virtio_gpu_cmd_get_edid)
                          : sizeof(*hdr);
    if (vgpu_chain_readable(chain) < req_size ||
        vgpu_chain_writable(chain) < n) {
        cmd->response_type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        return;
    }
    uint32_t scanout = 0;
    if (hdr->type == VIRTIO_GPU_CMD_GET_EDID) {
        READ(struct virtio_gpu_cmd_get_edid, req);
        scanout = req.scanout;
    }
    p->response = calloc(1, n);
    if (!p->response) {
        cmd->response_type = VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
        return;
    }
    p->length = n;
    cmd->response_type =
        virtio_gpu_virgl_display_response(gpu, hdr->type, scanout, p->response);
}

static void virgl_get_capset_info(virtio_gpu_state_t *gpu,
                                  struct virtio_gpu_request *cmd)
{
    struct vgpu_virgl_state *s = PRIV(gpu)->virgl;
    struct vgpu_pending_ctrl *p = &s->pending;
    const struct vgpu_chain *chain = p->chain;
    READ(struct virtio_gpu_get_capset_info, req);
    struct virtio_gpu_resp_capset_info body = {0};
    uint32_t id, version, size;
    if (!vgpu_renderer_capset_info(s->renderer, req.capset_index, &id, &version,
                                   &size)) {
        cmd->response_type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        return;
    }
    body.capset_id = id;
    body.capset_max_version = version;
    body.capset_max_size = size;
    if (vgpu_chain_writable(chain) < sizeof(body)) {
        cmd->response_type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        return;
    }
    p->response = malloc(sizeof(body));
    if (!p->response) {
        cmd->response_type = VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
        return;
    }
    memcpy(p->response, &body, sizeof(body));
    p->length = sizeof(body);
    cmd->response_type = VIRTIO_GPU_RESP_OK_CAPSET_INFO;
}

static void virgl_get_capset(virtio_gpu_state_t *gpu,
                             struct virtio_gpu_request *cmd)
{
    const struct virtio_gpu_ctrl_hdr *hdr = cmd->header;
    struct vgpu_virgl_state *s = PRIV(gpu)->virgl;
    struct vgpu_pending_ctrl *p = &s->pending;
    const struct vgpu_chain *chain = p->chain;
    READ(struct virtio_gpu_get_capset, req);
    uint32_t id, version, size;
    bool found = false;
    for (uint32_t i = 0; i < vgpu_renderer_capset_count(s->renderer); i++) {
        if (vgpu_renderer_capset_info(s->renderer, i, &id, &version, &size) &&
            id == req.capset_id) {
            found = true;
            break;
        }
    }
    size_t n;
    if (!found || req.capset_version > version ||
        __builtin_add_overflow(sizeof(*hdr), (size_t) size, &n) ||
        n > UINT32_MAX || n > vgpu_chain_writable(chain)) {
        cmd->response_type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        return;
    }
    p->response = calloc(1, n);
    if (!p->response) {
        cmd->response_type = VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
        return;
    }
    p->length = n;
    if (!vgpu_renderer_copy_capset(s->renderer, id, req.capset_version,
                                   (char *) p->response + sizeof(*hdr), size)) {
        cmd->response_type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        return;
    }
    cmd->response_type = VIRTIO_GPU_RESP_OK_CAPSET;
}

static void virgl_ctx_create(virtio_gpu_state_t *gpu,
                             struct virtio_gpu_request *cmd)
{
    const struct virtio_gpu_ctrl_hdr *hdr = cmd->header;
    const struct vgpu_context_id context = {.value = hdr->ctx_id};
    struct vgpu_virgl_state *s = PRIV(gpu)->virgl;
    const struct vgpu_chain *chain = s->pending.chain;
    READ(struct virtio_gpu_ctx_create, req);
    if (!hdr->ctx_id || context_index(s, hdr->ctx_id) != s->context_count) {
        cmd->response_type = VIRTIO_GPU_RESP_ERR_INVALID_CONTEXT_ID;
        return;
    }
    if (req.nlen > sizeof(req.debug_name) || req.context_init) {
        cmd->response_type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        return;
    }
    size_t size;
    if (s->context_count == SIZE_MAX ||
        __builtin_mul_overflow(s->context_count + 1, sizeof(uint32_t), &size)) {
        cmd->response_type = VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
        return;
    }
    uint32_t *ids = realloc(s->context_ids, size);
    if (!ids) {
        cmd->response_type = VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
        return;
    }
    s->context_ids = ids;
    uint32_t reply = native_status(vgpu_renderer_context_create(
        s->renderer, context, req.debug_name, req.nlen));
    if (reply == VIRTIO_GPU_RESP_OK_NODATA)
        s->context_ids[s->context_count++] = hdr->ctx_id;
    cmd->response_type = reply;
}

static void virgl_ctx_destroy(virtio_gpu_state_t *gpu,
                              struct virtio_gpu_request *cmd)
{
    const struct virtio_gpu_ctrl_hdr *hdr = cmd->header;
    const struct vgpu_context_id context = {.value = hdr->ctx_id};
    struct vgpu_virgl_state *s = PRIV(gpu)->virgl;
    REQUIRE_CONTEXT();
    uint32_t reply =
        native_status(vgpu_renderer_context_destroy(s->renderer, context));
    if (reply == VIRTIO_GPU_RESP_OK_NODATA) {
        size_t i = context_index(s, hdr->ctx_id);
        s->context_ids[i] = s->context_ids[--s->context_count];
    }
    cmd->response_type = reply;
}

static void virgl_ctx_resource(virtio_gpu_state_t *gpu,
                               struct virtio_gpu_request *cmd)
{
    const struct virtio_gpu_ctrl_hdr *hdr = cmd->header;
    const struct vgpu_context_id context = {.value = hdr->ctx_id};
    struct vgpu_virgl_state *s = PRIV(gpu)->virgl;
    const struct vgpu_chain *chain = s->pending.chain;
    READ(struct virtio_gpu_ctx_resource, req);
    REQUIRE_CONTEXT();
    REQUIRE_RESOURCE(req.resource_id);
    int status =
        hdr->type == VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE
            ? vgpu_renderer_context_attach(s->renderer, context, r->resource_id)
            : vgpu_renderer_context_detach(s->renderer, context,
                                           r->resource_id);
    cmd->response_type = native_status(status);
}

static void virgl_resource_create(virtio_gpu_state_t *gpu,
                                  struct virtio_gpu_request *cmd)
{
    const struct virtio_gpu_ctrl_hdr *hdr = cmd->header;
    struct vgpu_virgl_state *s = PRIV(gpu)->virgl;
    const struct vgpu_chain *chain = s->pending.chain;
    struct virtio_gpu_resource_create_3d req = {0};
    bool create_2d = hdr->type == VIRTIO_GPU_CMD_RESOURCE_CREATE_2D;
    if (create_2d) {
        READ(struct virtio_gpu_res_create_2d, req2);
        if (!virtio_gpu_valid_2d_format(req2.format)) {
            cmd->response_type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
            return;
        }
        req.resource_id = req2.resource_id;
        req.target = 2; /* PIPE_TEXTURE_2D */
        req.format = req2.format;
        req.bind = (1U << 1) | (1U << 3) | (1U << 18);
        req.width = req2.width;
        req.height = req2.height;
        req.depth = req.array_size = 1;
        req.flags = 1; /* VIRGL_RESOURCE_Y_0_TOP */
    } else if (!vgpu_chain_read(chain, 0, &req, sizeof(req))) {
        cmd->response_type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        return;
    }
    if (!req.resource_id || resource(s, req.resource_id)) {
        cmd->response_type = VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
        return;
    }
    if (!req.width || !req.height || !req.depth || !req.array_size ||
        req.target > 8 || req.last_level > 31) {
        cmd->response_type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        return;
    }
    struct vgpu_virgl_resource *r = calloc(1, sizeof(*r));
    if (!r) {
        cmd->response_type = VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
        return;
    }
    r->resource_id = (struct vgpu_resource_id) {.value = req.resource_id};
    struct vgpu_renderer_resource_args args;
#define ATTR(field) r->field = args.field = req.field
    ATTR(target);
    ATTR(format);
    ATTR(bind);
    ATTR(width);
    ATTR(height);
    ATTR(depth);
    ATTR(array_size);
    ATTR(last_level);
    ATTR(nr_samples);
    ATTR(flags);
#undef ATTR
    /* VirGL 1.2 lacks X8B8G8R8 storage. Its alpha variant has the same
     * byte layout. Keep the wire format in r so snapshots force opacity
     * for the primary plane but preserve the cursor's stored alpha. */
    if (create_2d && req.format == VIRTIO_GPU_FORMAT_X8B8G8R8_UNORM)
        args.format = VIRTIO_GPU_FORMAT_A8B8G8R8_UNORM;
    uint32_t reply = native_status(vgpu_renderer_resource_create(
        s->renderer, r->resource_id, &args, &r->base_stride));
    if (reply == VIRTIO_GPU_RESP_OK_NODATA) {
        list_push(&r->link, &s->resources);
    } else {
        free(r);
    }
    cmd->response_type = reply;
}

static void virgl_resource_release(virtio_gpu_state_t *gpu,
                                   struct virtio_gpu_request *cmd)
{
    const struct virtio_gpu_ctrl_hdr *hdr = cmd->header;
    struct vgpu_virgl_state *s = PRIV(gpu)->virgl;
    const struct vgpu_chain *chain = s->pending.chain;
    READ(struct virtio_gpu_res_unref, req);
    REQUIRE_RESOURCE(req.resource_id);
    bool unref = hdr->type == VIRTIO_GPU_CMD_RESOURCE_UNREF;
    int status =
        unref ? vgpu_renderer_resource_unref(s->renderer, r->resource_id)
              : vgpu_renderer_detach_backing(s->renderer, r->resource_id);
    uint32_t reply = native_status(status);
    if (reply == VIRTIO_GPU_RESP_OK_NODATA) {
        free_backing(r);
        if (unref) {
            virtio_gpu_unbind_resource(gpu, r->resource_id.value);
            list_del(&r->link);
            free(r);
        }
    }
    cmd->response_type = reply;
}

static void virgl_resource_attach_backing(virtio_gpu_state_t *gpu,
                                          struct virtio_gpu_request *cmd)
{
    struct vgpu_virgl_state *s = PRIV(gpu)->virgl;
    const struct vgpu_chain *chain = s->pending.chain;
    READ(struct virtio_gpu_res_attach_backing, req);
    REQUIRE_RESOURCE(req.resource_id);
    cmd->response_type = attach(chain, s, r, req.nr_entries);
}

static void virgl_submit_3d(virtio_gpu_state_t *gpu,
                            struct virtio_gpu_request *cmd)
{
    const struct virtio_gpu_ctrl_hdr *hdr = cmd->header;
    const struct vgpu_context_id context = {.value = hdr->ctx_id};
    struct vgpu_virgl_state *s = PRIV(gpu)->virgl;
    struct vgpu_pending_ctrl *p = &s->pending;
    const struct vgpu_chain *chain = p->chain;
    struct vgpu_renderer_fence_result *marker =
        hdr->flags & VIRTIO_GPU_FLAG_FENCE ? &p->marker : NULL;
    READ(struct virtio_gpu_cmd_submit, req);
    REQUIRE_CONTEXT();
    if (req.num_in_fences ||
        req.size > vgpu_chain_readable(chain) - sizeof(req)) {
        cmd->response_type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        return;
    }
    struct vgpu_renderer_commands *commands =
        vgpu_renderer_commands_create(req.size);
    if (!commands) {
        cmd->response_type = native_status(errno);
        return;
    }
    if (!vgpu_chain_read(chain, sizeof(req),
                         vgpu_renderer_commands_data(commands), req.size)) {
        vgpu_renderer_commands_destroy(commands);
        cmd->response_type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        return;
    }
    uint32_t reply = native_status(
        vgpu_renderer_submit(s->renderer, context, commands, marker));
    vgpu_renderer_commands_destroy(commands);
    cmd->response_type = reply;
}

static void virgl_transfer(virtio_gpu_state_t *gpu,
                           struct virtio_gpu_request *cmd)
{
    const struct virtio_gpu_ctrl_hdr *hdr = cmd->header;
    const struct vgpu_context_id context = {.value = hdr->ctx_id};
    struct vgpu_virgl_state *s = PRIV(gpu)->virgl;
    const struct vgpu_chain *chain = s->pending.chain;
    struct vgpu_renderer_transfer transfer = {0};
    struct vgpu_resource_id id;
    struct vgpu_context_id transfer_context = context;
    if (hdr->type == VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D) {
        READ(struct virtio_gpu_trans_to_host_2d, req);
        id = (struct vgpu_resource_id) {.value = req.resource_id};
        transfer_context = (struct vgpu_context_id) {0};
        transfer.x = req.r.x;
        transfer.y = req.r.y;
        transfer.width = req.r.width;
        transfer.height = req.r.height;
        transfer.depth = 1;
        transfer.offset = req.offset;
    } else {
        READ(struct virtio_gpu_transfer_host_3d, req);
        if (hdr->ctx_id) {
            REQUIRE_CONTEXT();
        }
        id = (struct vgpu_resource_id) {.value = req.resource_id};
        transfer.x = req.box.x;
        transfer.y = req.box.y;
        transfer.z = req.box.z;
        transfer.width = req.box.w;
        transfer.height = req.box.h;
        transfer.depth = req.box.d;
        transfer.offset = req.offset;
        transfer.level = req.level;
        transfer.stride = req.stride;
        transfer.layer_stride = req.layer_stride;
    }
    struct vgpu_virgl_resource *r = resource(s, id.value);
    if (!r) {
        cmd->response_type = VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
        return;
    }
    if (!valid_transfer(r, &transfer)) {
        cmd->response_type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        return;
    }
    int status =
        hdr->type == VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D
            ? vgpu_renderer_transfer_read(s->renderer, id, transfer_context,
                                          &transfer, r->backing)
            : vgpu_renderer_transfer_write(s->renderer, id, transfer_context,
                                           &transfer, r->backing);
    cmd->response_type = native_status(status);
}

#undef READ
#undef REQUIRE_RESOURCE
#undef REQUIRE_CONTEXT

static void publish_reply(virtio_gpu_state_t *gpu, struct vgpu_virgl_state *s)
{
    struct vgpu_pending_ctrl *p = &s->pending;
    if (!vgpu_chain_complete(&p->chain, p->response ? p->response : &p->header,
                             p->length))
        virtio_gpu_set_fail(gpu);
    cancel_pending(s);
}

static enum vgpu_virgl_dispatch finish_ctrl(
    virtio_gpu_state_t *gpu,
    struct vgpu_virgl_state *s,
    const struct vgpu_renderer_fence_result *marker)
{
    struct vgpu_pending_ctrl *p = &s->pending;
    if (p->flush && !flush_scanouts(gpu, p))
        return VGPU_VIRGL_DEFERRED;
    if ((p->header.flags & VIRTIO_GPU_FLAG_FENCE) &&
        p->header.type < VIRTIO_GPU_RESP_ERR_UNSPEC) {
        uint32_t native_fence = marker ? marker->id : 0;
        int rc = marker ? marker->status
                        : vgpu_renderer_fence(s->renderer, &native_fence);
        /* Retry a transient allocation failure once, before any other
         * renderer command can change the current context. Never replay the
         * command itself or report it as rejected after it took effect. */
        if (rc == ENOMEM || rc == -ENOMEM || rc == EAGAIN || rc == -EAGAIN)
            rc = vgpu_renderer_fence(s->renderer, &native_fence);
        if (rc || !native_fence) {
            /* No proof of completion. Leave the head unused and keep any
             * retained backing alive until RESET or SHUTDOWN acknowledges. */
            cancel_pending(s);
            virtio_gpu_set_fail(gpu);
            return VGPU_VIRGL_FENCE_FAILED;
        }
        s->native_guest = native_fence;
        return VGPU_VIRGL_DEFERRED;
    }
    publish_reply(gpu, s);
    return VGPU_VIRGL_DONE;
}

static enum vgpu_virgl_dispatch vgpu_virgl_dispatch_ctrl(
    virtio_gpu_state_t *gpu,
    uint16_t head)
{
    struct vgpu_virgl_state *s = PRIV(gpu)->virgl;
    if (s && s->pending.chain)
        return VGPU_VIRGL_DEFERRED;
    struct vgpu_chain *chain = s ? vgpu_chain_open(gpu, 0, head) : NULL;
    if (!chain ||
        vgpu_chain_writable(chain) < sizeof(struct virtio_gpu_ctrl_hdr))
        goto invalid;
    struct virtio_gpu_ctrl_hdr hdr;
    if (!vgpu_chain_read(chain, 0, &hdr, sizeof(hdr)) ||
        !((hdr.type >= VIRTIO_GPU_CMD_GET_DISPLAY_INFO &&
           hdr.type <= VIRTIO_GPU_CMD_SET_SCANOUT_BLOB) ||
          (hdr.type >= VIRTIO_GPU_CMD_CTX_CREATE &&
           hdr.type <= VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB)))
        goto invalid;
    if ((hdr.flags & VIRTIO_GPU_FLAG_FENCE) && s->native_guest) {
        vgpu_chain_cancel(&chain);
        return VGPU_VIRGL_DEFERRED;
    }
    struct vgpu_pending_ctrl *p = &s->pending;
    p->chain = chain;
    p->length = sizeof(hdr);
    virtio_gpu_cmd_func handler = virtio_gpu_lookup_command(gpu, hdr.type);
    struct virtio_gpu_request cmd = {
        .header = &hdr, .response_type = VIRTIO_GPU_RESP_ERR_UNSPEC};
    if ((hdr.flags & ~VIRTIO_GPU_FLAG_FENCE) || hdr.ring_idx)
        cmd.response_type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
    else if (handler)
        handler(gpu, &cmd);
    p->header.type = cmd.response_type;
    const struct vgpu_renderer_fence_result *marker =
        hdr.type == VIRTIO_GPU_CMD_SUBMIT_3D &&
                (hdr.flags & VIRTIO_GPU_FLAG_FENCE)
            ? &p->marker
            : NULL;
    if (hdr.flags & VIRTIO_GPU_FLAG_FENCE) {
        p->header.flags = VIRTIO_GPU_FLAG_FENCE;
        p->header.fence_id = hdr.fence_id;
    }
    if (p->header.type >= VIRTIO_GPU_RESP_ERR_UNSPEC)
        p->length = sizeof(hdr);
    if (p->response)
        memcpy(p->response, &p->header, sizeof(hdr));
    return finish_ctrl(gpu, s, marker);
invalid:
    vgpu_chain_cancel(&chain);
    virtio_gpu_set_fail(gpu);
    return VGPU_VIRGL_INVALID_CHAIN;
}

static uint64_t gpu_now_ns(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t) now.tv_sec * 1000000000 + now.tv_nsec;
}

void vgpu_virgl_tick(virtio_gpu_state_t *gpu, uint64_t now_ns)
{
    if (!vgpu_virgl_active(gpu))
        return;
    struct vgpu_virgl_state *s = PRIV(gpu)->virgl;
    if (now_ns < poll_deadline_ns(s))
        return;
    uint32_t watermark = 0;
    bool ok = vgpu_renderer_poll(s->renderer, &watermark);
    /* Slot service may take longer than one interval. Schedule from the
     * acknowledged borrow return, not the expired entry deadline, so guest
     * execution gets an interval before the next parked POLL. */
    s->last_poll_ack_ns = gpu_now_ns();
    if (!ok || (gpu->Status & VIRTIO_STATUS__DEVICE_NEEDS_RESET))
        return;
    bool retired = s->native_guest && s->native_guest <= watermark;
    if (retired)
        s->native_guest = 0;
    struct vgpu_pending_ctrl *p = &s->pending;
    if (p->chain) {
        if (!vgpu_chain_current(p->chain))
            cancel_pending(s);
        else if (p->flush) {
            /* An older canceled fence can retire during this retry. */
            if (finish_ctrl(gpu, s, NULL) != VGPU_VIRGL_DONE)
                return;
        } else if (retired)
            publish_reply(gpu, s);
    }
    /* Continue queued heads without requiring a fresh MMIO notification. */
    if (!s->pending.chain && gpu->queues[0].ready &&
        (gpu->Status & VIRTIO_STATUS__DRIVER_OK))
        virtio_gpu_virgl_resume_ctrl(gpu);
}

static uint32_t cursor_command(virtio_gpu_state_t *gpu,
                               const struct virtio_gpu_update_cursor *req)
{
    if ((req->hdr.flags & ~VIRTIO_GPU_FLAG_FENCE) || req->hdr.ring_idx)
        return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
    uint32_t id = req->pos.scanout_id;
    if (!virtio_gpu_scanout(gpu, id))
        return VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID;
    if (req->hdr.type == VIRTIO_GPU_CMD_MOVE_CURSOR || !req->resource_id)
        return virtio_gpu_update_cursor(gpu, req, NULL)
                   ? VIRTIO_GPU_RESP_OK_NODATA
                   : VIRTIO_GPU_RESP_ERR_UNSPEC;
    struct vgpu_virgl_resource *r =
        resource(PRIV(gpu)->virgl, req->resource_id);
    if (!r)
        return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
    if (!displayable(r) || r->width > 64 || r->height > 64 ||
        req->hot_x >= r->width || req->hot_y >= r->height)
        return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;

    struct virtio_gpu_rect crop = {0, 0, r->width, r->height};
    if (!publish_snapshot(gpu, r, id, &crop, req).queued)
        return VIRTIO_GPU_RESP_ERR_UNSPEC;
    return VIRTIO_GPU_RESP_OK_NODATA;
}

static void virgl_cursor(virtio_gpu_state_t *gpu,
                         struct virtio_gpu_request *cmd)
{
    cmd->response_type = cursor_command(gpu, cmd->cursor);
}

static void vgpu_virgl_dispatch_cursor(virtio_gpu_state_t *gpu, uint16_t head)
{
    struct vgpu_chain *chain = vgpu_chain_open(gpu, 1, head);
    struct virtio_gpu_update_cursor req;
    if (!chain || !vgpu_chain_read(chain, 0, &req, sizeof(req)) ||
        (req.hdr.type != VIRTIO_GPU_CMD_UPDATE_CURSOR &&
         req.hdr.type != VIRTIO_GPU_CMD_MOVE_CURSOR))
        goto invalid;

    bool fenced = (req.hdr.flags & VIRTIO_GPU_FLAG_FENCE) != 0;
    if (fenced && vgpu_chain_writable(chain) < sizeof(req.hdr))
        goto invalid;

    struct virtio_gpu_request cmd = {.cursor = &req};
    virtio_gpu_cmd_func handler = virtio_gpu_lookup_command(gpu, req.hdr.type);
    if (!handler)
        goto invalid;
    handler(gpu, &cmd);
    uint32_t type = cmd.response_type;
    struct virtio_gpu_ctrl_hdr out = {0};
    if (fenced) {
        out = (struct virtio_gpu_ctrl_hdr) {
            .type = type,
            .flags = VIRTIO_GPU_FLAG_FENCE,
            .fence_id = req.hdr.fence_id,
        };
    } else if (type != VIRTIO_GPU_RESP_OK_NODATA &&
               type != VIRTIO_GPU_RESP_ERR_UNSPEC) {
        /* Ordinary cursor requests have no reply buffer. Display failures
         * can leave the previous image active. Malformed commands are fatal. */
        goto invalid;
    }
    if (!vgpu_chain_complete(&chain, &out, fenced ? sizeof(out) : 0))
        virtio_gpu_set_fail(gpu);
    return;

invalid:
    vgpu_chain_cancel(&chain);
    virtio_gpu_set_fail(gpu);
}

static bool virgl_dispatch(virtio_gpu_state_t *gpu,
                           unsigned index,
                           uint16_t head)
{
    if (!index)
        return vgpu_virgl_dispatch_ctrl(gpu, head) == VGPU_VIRGL_DONE;
    vgpu_virgl_dispatch_cursor(gpu, head);
    return !(gpu->Status & VIRTIO_STATUS__DEVICE_NEEDS_RESET);
}

/* Once VirGL is negotiated, all resource and cursor commands share its
 * resource namespace. Unimplemented optional commands return ERR_UNSPEC. */
const struct virtio_gpu_cmd_backend vgpu_virgl_backend = {
    .dispatch_sg = virgl_dispatch,
    .reset = virtio_gpu_virgl_reset,
    .set_scanout = virgl_set_scanout,
    .resource_flush = virgl_resource_flush,
    .get_display_info = virgl_display_info,
    .get_edid = virgl_display_info,
    .get_capset_info = virgl_get_capset_info,
    .get_capset = virgl_get_capset,
    .ctx_create = virgl_ctx_create,
    .ctx_destroy = virgl_ctx_destroy,
    .ctx_attach_resource = virgl_ctx_resource,
    .ctx_detach_resource = virgl_ctx_resource,
    .resource_create_2d = virgl_resource_create,
    .resource_create_3d = virgl_resource_create,
    .resource_unref = virgl_resource_release,
    .resource_detach_backing = virgl_resource_release,
    .resource_attach_backing = virgl_resource_attach_backing,
    .submit_3d = virgl_submit_3d,
    .transfer_to_host_2d = virgl_transfer,
    .transfer_to_host_3d = virgl_transfer,
    .transfer_from_host_3d = virgl_transfer,
    .update_cursor = virgl_cursor,
    .move_cursor = virgl_cursor,
};

void virtio_gpu_abort_start(virtio_gpu_state_t *gpu)
{
    /* No guest commands have borrowed memory. There is no worker to finish. */
    release_client(gpu);
}

bool virtio_gpu_finish(virtio_gpu_state_t *gpu)
{
    /* A bound renderer owns a live client even when the guest never opted
     * into 3D. On context loss there is no acknowledgement permitting us
     * to free retained backing. Leave it alive until the process exits. */
    struct vgpu_renderer *client = PRIV(gpu)->virgl->renderer;
    bool ok = vgpu_renderer_shutdown(client);
    if (ok)
        release_client(gpu);
    vgpu_renderer_client_detached(client);
    return ok;
}

int virtio_gpu_service(virtio_gpu_state_t *gpu, int timeout)
{
    if (!vgpu_virgl_active(gpu))
        return timeout;
    vgpu_virgl_tick(gpu, gpu_now_ns());
    /* A synchronous poll may have changed the deadline while we waited. */
    return timeout ? vgpu_virgl_poll_timeout(gpu, gpu_now_ns(), timeout) : 0;
}
