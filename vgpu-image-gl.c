#include <errno.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdlib.h>

#include "vgpu-frame.h"
#include "vgpu-gl-internal.h"

/* Primary has two slots. Cursor has one extra so that a new snapshot
 * may fail without losing the previous pending one. A spare counts as
 * part of the budget. */
struct snapshot_plane {
    unsigned live;
    GLuint spare;
    uint32_t width, height;
};

struct vgpu_image_pool {
    GLuint copy_program, copy_vao, copy_fbo, copy_sampler;
    struct vgpu_gpu_image *images;
    struct snapshot_plane planes[VIRTIO_GPU_MAX_SCANOUTS][2];
};

struct vgpu_gpu_image {
    struct snapshot_plane *plane;
    uint32_t width, height;
    bool reusable;
    GLuint texture;
    GLsync fence;
    atomic_bool retired;
    struct vgpu_gpu_image *next;
};

struct vgpu_image_pool *vgpu_image_pool_create(void)
{
    return calloc(1, sizeof(struct vgpu_image_pool));
}

void vgpu_image_pool_destroy(struct vgpu_image_pool *pool, bool root_current)
{
    if (!pool)
        return;
    if (root_current) {
        /* Final teardown has no concurrent image owner. Complete the last
         * presenter uses before returning all outstanding storage credits. */
        glFinish();
        glDeleteFramebuffers(1, &pool->copy_fbo);
        glDeleteVertexArrays(1, &pool->copy_vao);
        glDeleteSamplers(1, &pool->copy_sampler);
        glDeleteProgram(pool->copy_program);
        for (unsigned i = 0; i < VIRTIO_GPU_MAX_SCANOUTS; i++)
            for (unsigned j = 0; j < 2; j++)
                glDeleteTextures(1, &pool->planes[i][j].spare);
    }
    while (pool->images) {
        struct vgpu_gpu_image *image = pool->images;
        pool->images = image->next;
        if (root_current) {
            if (image->fence)
                glDeleteSync(image->fence);
            glDeleteTextures(1, &image->texture);
        }
        free(image);
    }
    free(pool);
}

struct vgpu_image_view vgpu_image_get_view(const struct vgpu_gpu_image *image)
{
    if (!image)
        return (struct vgpu_image_view) {0};
    return (struct vgpu_image_view) {.texture = image->texture,
                                     .width = image->width,
                                     .height = image->height};
}

void vgpu_image_retire(struct vgpu_gpu_image *image)
{
    if (image)
        atomic_store_explicit(&image->retired, true, memory_order_release);
}

void vgpu_image_retire_replaced(struct vgpu_gpu_image *old,
                                const struct vgpu_gpu_image *next)
{
    if (old && next && old->plane == next->plane && old->width == next->width &&
        old->height == next->height)
        old->reusable = true;
    vgpu_image_retire(old);
}

void vgpu_gl_collect_retired(struct vgpu_gl_domain *d)
{
    if (vgpu_gl_domain_failed(d))
        return;
    struct vgpu_gl_context *saved = vgpu_gl_current(d);
    struct vgpu_image_pool *pool = vgpu_gl_pool(d);
    struct vgpu_gpu_image **link = &pool->images;
    while (*link) {
        struct vgpu_gpu_image *image = *link;
        if (!atomic_load_explicit(&image->retired, memory_order_acquire)) {
            link = &image->next;
            continue;
        }
        /* All contexts share sync objects and the domain orders their
         * work. Poll in place when retaining the texture. Bind root before
         * deleting anything that could alter another context's bindings. */
        struct snapshot_plane *plane = image->plane;
        bool reuse = image->reusable && plane->live == 2 && !plane->spare;
        if ((!reuse || !vgpu_gl_current(d)) &&
            vgpu_gl_context_make_current(d, vgpu_gl_root(d)))
            break;
        if (!image->fence) {
            image->fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
            glFlush();
            if (!image->fence) {
                vgpu_gl_domain_fail(d);
                break;
            }
        }
        GLenum status = glClientWaitSync(image->fence, 0, 0);
        if (status != GL_ALREADY_SIGNALED && status != GL_CONDITION_SATISFIED) {
            if (status == GL_WAIT_FAILED) {
                vgpu_gl_domain_fail(d);
                break;
            }
            link = &image->next;
            continue;
        }
        glDeleteSync(image->fence);
        if (reuse) {
            plane->spare = image->texture;
            plane->width = image->width;
            plane->height = image->height;
        } else {
            glDeleteTextures(1, &image->texture);
        }
        if (!--plane->live && plane->spare) {
            glDeleteTextures(1, &plane->spare);
            plane->spare = 0;
        }
        *link = image->next;
        free(image);
    }
    if (vgpu_gl_current(d) != saved)
        vgpu_gl_restore(d, saved);
}

static bool create_copy_objects(struct vgpu_image_pool *pool)
{
    if (pool->copy_program)
        return true;
    const char *vs =
        "#version 330 core\n"
        "void main(){vec2 p=vec2(gl_VertexID&1,gl_VertexID>>1);"
        "gl_Position=vec4(p*2-1,0,1);}";
    const char *fs =
        "#version 330 core\n"
        "uniform sampler2D source; uniform ivec4 crop; uniform int height;"
        "uniform bool top,opaque; out vec4 color; void main(){"
        "ivec2 p=crop.xy+ivec2(gl_FragCoord.xy);"
        /* VirGL's Y_0_TOP storage maps logical top rows to native high Y.
         * Native texture channels already represent logical color; only primary
         * X opacity needs normalization after the scoped identity swizzle. */
        "if(top)p.y=height-1-p.y; color=texelFetch(source,p,0);"
        "if(opaque)color.a=1;}";
    pool->copy_program = vgpu_gl_program_create(vs, fs);
    if (!pool->copy_program)
        return false;
    glGenVertexArrays(1, &pool->copy_vao);
    glGenFramebuffers(1, &pool->copy_fbo);
    glGenSamplers(1, &pool->copy_sampler);
    glSamplerParameteri(pool->copy_sampler, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glSamplerParameteri(pool->copy_sampler, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    return true;
}

int vgpu_gl_snapshot(struct vgpu_gl_domain *d,
                     uint32_t scanout,
                     bool cursor,
                     uint32_t texture,
                     uint32_t width,
                     uint32_t height,
                     uint32_t format,
                     const struct virtio_gpu_rect *crop,
                     bool y_0_top,
                     struct vgpu_gpu_image **out)
{
    *out = NULL;
    bool opaque;
    switch (format) {
    case VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM:
    case VIRTIO_GPU_FORMAT_X8R8G8B8_UNORM:
    case VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM:
    case VIRTIO_GPU_FORMAT_X8B8G8R8_UNORM:
        /* Dumb cursor resources carry alpha in X, as on the CPU/SDL path. */
        opaque = !cursor;
        break;
    case VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM:
    case VIRTIO_GPU_FORMAT_A8R8G8B8_UNORM:
    case VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM:
    case VIRTIO_GPU_FORMAT_A8B8G8R8_UNORM:
        opaque = false;
        break;
    default:
        return EINVAL;
    }
    if (!crop || scanout >= VIRTIO_GPU_MAX_SCANOUTS || !crop->width ||
        !crop->height || width > INT_MAX || height > INT_MAX ||
        crop->x > width || crop->width > width - crop->x || crop->y > height ||
        crop->height > height - crop->y)
        return EINVAL;
    struct vgpu_image_pool *pool = vgpu_gl_pool(d);
    struct snapshot_plane *plane = &pool->planes[scanout][cursor];
    struct vgpu_gpu_image *image;
    if (plane->live == (cursor ? 3u : 2u)) {
        if (!cursor)
            return 0;
        /* SDL drains its claims before servicing another renderer request.
         * Only the presenter and the latest cursor can still own an image.
         * An acquire pairs with the last owner's release, never reclaim
         * an image that is merely waiting to be displayed. */
        for (image = pool->images; image; image = image->next)
            if (image->plane == plane &&
                atomic_load_explicit(&image->retired, memory_order_acquire))
                break;
        if (!image)
            return 0;
        image->reusable = false;
        atomic_store_explicit(&image->retired, false, memory_order_relaxed);
    } else {
        image = calloc(1, sizeof(*image));
        if (!image)
            return ENOMEM;
        image->plane = plane;
        atomic_init(&image->retired, false);
        image->next = pool->images;
        pool->images = image;
        plane->live++;
    }
    struct vgpu_gl_context *saved = vgpu_gl_current(d);
    bool ok = false, metadata = false;
    GLint base = 0, max = 0, swizzle[4];
    if (vgpu_gl_context_make_current(d, vgpu_gl_root(d)))
        goto done;
    /* The copy context is ordered after all previous readers by
     * the domain. Retire the collector's sync on the GPU timeline
     * before reusing a slot. No CPU wait for cursor space. */
    if (image->fence) {
        glWaitSync(image->fence, 0, GL_TIMEOUT_IGNORED);
        glDeleteSync(image->fence);
        image->fence = NULL;
    }
    if (image->texture) {
        if (plane->spare)
            glDeleteTextures(1, &plane->spare);
        plane->spare = image->texture;
        plane->width = image->width;
        plane->height = image->height;
        image->texture = 0;
    }
    image->width = crop->width;
    image->height = crop->height;
    if (!create_copy_objects(pool) || !glIsTexture(texture))
        goto restore;
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texture);
    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, &base);
    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, &max);
    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_RGBA, swizzle);
    metadata = true;
    const GLint identity[] = {GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA};
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    glTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_RGBA, identity);
    if (plane->spare && plane->width == crop->width &&
        plane->height == crop->height) {
        image->texture = plane->spare;
        plane->spare = 0;
    } else {
        if (plane->spare) {
            glDeleteTextures(1, &plane->spare);
            plane->spare = 0;
        }
        glGenTextures(1, &image->texture);
        glBindTexture(GL_TEXTURE_2D, image->texture);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, crop->width, crop->height, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, pool->copy_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           image->texture, 0);
    GLenum fbo_status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    GLenum setup_error = glGetError();
    if (fbo_status == GL_FRAMEBUFFER_COMPLETE && setup_error == GL_NO_ERROR) {
        glViewport(0, 0, crop->width, crop->height);
        glDisable(GL_BLEND);
        glUseProgram(pool->copy_program);
        glUniform1i(glGetUniformLocation(pool->copy_program, "source"), 0);
        glUniform4i(glGetUniformLocation(pool->copy_program, "crop"), crop->x,
                    crop->y, crop->width, crop->height);
        glUniform1i(glGetUniformLocation(pool->copy_program, "height"), height);
        glUniform1i(glGetUniformLocation(pool->copy_program, "top"), y_0_top);
        glUniform1i(glGetUniformLocation(pool->copy_program, "opaque"), opaque);
        glBindVertexArray(pool->copy_vao);
        glBindTexture(GL_TEXTURE_2D, texture);
        glBindSampler(0, pool->copy_sampler);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        ok = glGetError() == GL_NO_ERROR;
    }
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           0, 0);
    glBindSampler(0, 0);
    /* A generated texture name need not have valid storage after a
     * failed allocation. Never recycle that name as a same-size spare. */
    if (cursor && !ok && image->texture) {
        glDeleteTextures(1, &image->texture);
        image->texture = 0;
    }
restore:
    if (metadata) {
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, base);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, max);
        glTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_RGBA, swizzle);
        glBindTexture(GL_TEXTURE_2D, 0);
    }
    ok &= vgpu_gl_restore(d, saved);
done:
    if (!ok) {
        vgpu_image_retire(image);
        return EIO;
    }
    *out = image;
    return 0;
}
