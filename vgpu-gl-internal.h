#pragma once

#include <epoxy/gl.h>

#include "vgpu-gl.h"

/* Private to the GL implementation. Only the domain changes native context
 * bindings. A saved NULL context means that the caller was detached. */
struct vgpu_gl_context *vgpu_gl_current(struct vgpu_gl_domain *d);
struct vgpu_gl_context *vgpu_gl_root(struct vgpu_gl_domain *d);
struct vgpu_gl_context *vgpu_gl_window_context_create(
    struct vgpu_gl_domain *d,
    struct SDL_Window *window);
bool vgpu_gl_restore(struct vgpu_gl_domain *d, struct vgpu_gl_context *saved);
void vgpu_gl_domain_fail(struct vgpu_gl_domain *d);

/* The caller owns the linked program in its current context. */
GLuint vgpu_gl_program_create(const char *vs, const char *fs);

/* One pool per share group. Destroy while root is current or, on a failed
 * bind, release only host storage and leave GL objects to native teardown. */
struct vgpu_image_pool;
struct vgpu_image_pool *vgpu_image_pool_create(void);
void vgpu_image_pool_destroy(struct vgpu_image_pool *pool, bool root_current);
struct vgpu_image_pool *vgpu_gl_pool(struct vgpu_gl_domain *d);

/* NULL yields an empty view. A texture is borrowed until retirement. The
 * presenter can sample a snapshot but cannot modify the pool's ownership,
 * synchronization or reuse bookkeeping. */
struct vgpu_image_view {
    GLuint texture;
    uint32_t width, height;
};
struct vgpu_image_view vgpu_image_get_view(const struct vgpu_gpu_image *image);
/* Retire the previous image. A NULL replacement clears the plane. */
void vgpu_image_retire_replaced(struct vgpu_gpu_image *old,
                                const struct vgpu_gpu_image *next);
