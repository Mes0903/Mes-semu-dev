#pragma once

#include <stdbool.h>
#include <stdint.h>

struct SDL_Window;
struct SDL_Rect;
struct vgpu_display_cpu_payload;
struct vgpu_gl_domain;
struct vgpu_gl_context;
struct vgpu_gl_presenter;
struct vgpu_gpu_image;
struct virtio_gpu_rect;

/* Acceptance commits the plane, including transfer of an owned image.
 * A failed first restore is reported even if the domain recovered on retry. */
struct vgpu_gl_update {
    bool accepted;
    bool restore_failed;
};

/* Renderer/winsys-private source texture values never enter the display bridge.
 * Snapshots have one logical owner; retirement is the sole any-thread action.
 * Main collects after GPU completion or orders a retired cursor's next
 * write after all prior reads. *out is NULL on error. Success with NULL
 * means all slots are held (two per primary, three per cursor). */
int vgpu_gl_snapshot(struct vgpu_gl_domain *d,
                     uint32_t scanout,
                     bool cursor,
                     uint32_t texture,
                     uint32_t width,
                     uint32_t height,
                     uint32_t format,
                     const struct virtio_gpu_rect *crop,
                     bool y_0_top,
                     struct vgpu_gpu_image **out);
struct vgpu_gl_update vgpu_gl_presenter_take_image(
    struct vgpu_gl_presenter *p,
    struct vgpu_gpu_image **image,
    bool cursor);
void vgpu_gl_collect_retired(struct vgpu_gl_domain *d);

/* Main-thread-only winsys. The domain owns SDL video and its hidden root;
 * callers destroy borrowed renderer contexts and presenters before the domain.
 * A presenter borrows its window, which the window backend destroys afterward.
 * Except for make-current and destruction of the current context, operations
 * restore the caller's context and drawable. After a terminal domain failure
 * only native teardown is safe.
 */
struct vgpu_gl_domain *vgpu_gl_domain_create(void);
bool vgpu_gl_domain_failed(const struct vgpu_gl_domain *d);
void vgpu_gl_domain_destroy(struct vgpu_gl_domain *d);
struct vgpu_gl_context *vgpu_gl_context_create(struct vgpu_gl_domain *d,
                                               int major,
                                               int minor);
int vgpu_gl_context_make_current(struct vgpu_gl_domain *d,
                                 struct vgpu_gl_context *ctx);
void vgpu_gl_context_destroy(struct vgpu_gl_domain *d,
                             struct vgpu_gl_context *ctx);
struct vgpu_gl_presenter *vgpu_gl_presenter_create(struct vgpu_gl_domain *d,
                                                   struct SDL_Window *window);
struct vgpu_gl_update vgpu_gl_presenter_set_cpu(
    struct vgpu_gl_presenter *p,
    const struct vgpu_display_cpu_payload *frame,
    bool cursor);
struct vgpu_gl_update vgpu_gl_presenter_clear(struct vgpu_gl_presenter *p,
                                              bool cursor);
/* True once the swap was issued, including when context restore fails. */
bool vgpu_gl_presenter_present(struct vgpu_gl_presenter *p,
                               int width,
                               int height,
                               const struct SDL_Rect *cursor);
void vgpu_gl_presenter_destroy(struct vgpu_gl_presenter *p);
