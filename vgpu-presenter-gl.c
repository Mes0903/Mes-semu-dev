#include <SDL.h>
#include <limits.h>
#include <stdlib.h>

#include "vgpu-display-bridge.h"
#include "vgpu-gl-internal.h"

struct vgpu_gl_presenter {
    struct vgpu_gl_domain *domain;
    struct vgpu_gl_context *context;
    SDL_Window *window;
    GLuint program, vao;
    GLuint uploads[2]; /* Owned CPU-upload textures only. */
    GLint rect_uniform;
    int primary_width, primary_height;
    struct vgpu_gpu_image *images[2];
};

static struct vgpu_gl_update replace_image(struct vgpu_gl_presenter *p,
                                           struct vgpu_gpu_image *image,
                                           bool cursor)
{
    struct vgpu_gl_domain *d = p->domain;
    struct vgpu_gl_context *saved = vgpu_gl_current(d);
    /* Present binds the image at draw time and leaves it unbound. Only
     * replacing a CPU upload needs GL work at acceptance. */
    if (vgpu_gl_domain_failed(d))
        return (struct vgpu_gl_update) {.restore_failed = true};
    if (p->uploads[cursor]) {
        if (vgpu_gl_context_make_current(d, p->context))
            return (struct vgpu_gl_update) {.restore_failed =
                                                vgpu_gl_domain_failed(d)};
        glDeleteTextures(1, &p->uploads[cursor]);
        p->uploads[cursor] = 0;
    }
    vgpu_image_retire_replaced(p->images[cursor], image);
    p->images[cursor] = image;
    if (!cursor) {
        struct vgpu_image_view view = vgpu_image_get_view(image);
        p->primary_width = view.width;
        p->primary_height = view.height;
    }
    return (struct vgpu_gl_update) {
        .accepted = true, .restore_failed = !vgpu_gl_restore(d, saved)};
}

struct vgpu_gl_update vgpu_gl_presenter_take_image(
    struct vgpu_gl_presenter *p,
    struct vgpu_gpu_image **image,
    bool cursor)
{
    if (!image || !*image)
        return (struct vgpu_gl_update) {0};
    struct vgpu_gl_update update = replace_image(p, *image, cursor);
    if (update.accepted)
        *image = NULL;
    return update;
}

struct vgpu_gl_presenter *vgpu_gl_presenter_create(struct vgpu_gl_domain *d,
                                                   SDL_Window *window)
{
    struct vgpu_gl_presenter *p = calloc(1, sizeof(*p));
    if (!p)
        return NULL;
    p->domain = d;
    p->window = window;
    p->context = vgpu_gl_window_context_create(d, window);
    if (!p->context) {
        free(p);
        return NULL;
    }
    bool ready = false;
    struct vgpu_gl_context *saved = vgpu_gl_current(d);
    if (vgpu_gl_context_make_current(d, p->context))
        goto restore;
    /* Uploaded row zero is the image's top row. Invert only the destination
     * vertex Y, so neither CPU bytes nor texture coordinates need a copy. */
    const char *vs =
        "#version 330 core\n"
        "uniform vec4 rect; out vec2 uv; void main(){"
        "vec2 v=vec2(gl_VertexID&1,gl_VertexID>>1); uv=v;"
        "vec2 q=rect.xy+v*rect.zw; gl_Position=vec4(q.x*2-1,1-q.y*2,0,1);}";
    const char *fs =
        "#version 330 core\n"
        "uniform sampler2D image; in vec2 uv; out vec4 color;"
        "void main(){color=texture(image,uv);}";
    p->program = vgpu_gl_program_create(vs, fs);
    if (!p->program)
        goto restore;
    p->rect_uniform = glGetUniformLocation(p->program, "rect");
    glGenVertexArrays(1, &p->vao);
    glUseProgram(p->program);
    glUniform1i(glGetUniformLocation(p->program, "image"), 0);
    /* Presentation is driven by main's service budget, not the host vblank.
     * A driver that rejects disabling vsync must not stall future slot work. */
    if (SDL_GL_SetSwapInterval(0) && SDL_GL_GetSwapInterval() != 0)
        goto restore;
    ready = true;
restore:
    vgpu_gl_restore(d, saved);
    if (ready && !vgpu_gl_domain_failed(d))
        return p;
    vgpu_gl_presenter_destroy(p);
    return NULL;
}

/* Decode the original eight packed CPU layouts through GL texture swizzles.
 * Cursor X bytes remain alpha, matching GPU snapshots and the SDL backend's
 * established policy; only primary X bytes normalize to opaque. */
static bool cpu_swizzle(enum virtio_gpu_formats format,
                        bool cursor,
                        GLint swizzle[4])
{
    bool x = false;
    switch (format) {
    case VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM:
        x = true;
        /* fall through */
    case VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM:
        swizzle[0] = GL_BLUE;
        swizzle[1] = GL_GREEN;
        swizzle[2] = GL_RED;
        swizzle[3] = GL_ALPHA;
        break;
    case VIRTIO_GPU_FORMAT_X8R8G8B8_UNORM:
        x = true;
        /* fall through */
    case VIRTIO_GPU_FORMAT_A8R8G8B8_UNORM:
        swizzle[0] = GL_GREEN;
        swizzle[1] = GL_BLUE;
        swizzle[2] = GL_ALPHA;
        swizzle[3] = GL_RED;
        break;
    case VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM:
        x = true;
        /* fall through */
    case VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM:
        swizzle[0] = GL_RED;
        swizzle[1] = GL_GREEN;
        swizzle[2] = GL_BLUE;
        swizzle[3] = GL_ALPHA;
        break;
    case VIRTIO_GPU_FORMAT_X8B8G8R8_UNORM:
        x = true;
        /* fall through */
    case VIRTIO_GPU_FORMAT_A8B8G8R8_UNORM:
        swizzle[0] = GL_ALPHA;
        swizzle[1] = GL_BLUE;
        swizzle[2] = GL_GREEN;
        swizzle[3] = GL_RED;
        break;
    default:
        return false;
    }
    if (x && !cursor)
        swizzle[3] = GL_ONE;
    return true;
}

struct vgpu_gl_update vgpu_gl_presenter_set_cpu(
    struct vgpu_gl_presenter *p,
    const struct vgpu_display_cpu_payload *frame,
    bool cursor)
{
    GLint swizzle[4], limit;
    if (!frame || !frame->pixels || !frame->width || !frame->height ||
        frame->bits_per_pixel != 32 || frame->width > INT_MAX / 4 ||
        frame->height > INT_MAX || frame->stride < frame->width * 4 ||
        frame->stride % 4 || frame->stride / 4 > INT_MAX ||
        !cpu_swizzle(frame->format, cursor, swizzle))
        return (struct vgpu_gl_update) {0};
    struct vgpu_gl_domain *d = p->domain;
    struct vgpu_gl_context *saved = vgpu_gl_current(d);
    if (vgpu_gl_context_make_current(d, p->context))
        return (struct vgpu_gl_update) {.restore_failed =
                                            vgpu_gl_domain_failed(d)};
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &limit);
    GLuint texture = 0;
    if (frame->width <= (uint32_t) limit && frame->height <= (uint32_t) limit) {
        /* Commit a new texture only after a successful upload. The immutable
         * CPU payload is borrowed for this call and may be freed on return. */
        glGenTextures(1, &texture);
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_RGBA, swizzle);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, frame->stride / 4);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, frame->width, frame->height, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, frame->pixels);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        if (glGetError() != GL_NO_ERROR) {
            glDeleteTextures(1, &texture);
            texture = 0;
        }
    }
    if (texture) {
        vgpu_image_retire(p->images[cursor]);
        p->images[cursor] = NULL;
        glDeleteTextures(1, &p->uploads[cursor]);
        p->uploads[cursor] = texture;
        if (!cursor) {
            p->primary_width = frame->width;
            p->primary_height = frame->height;
        }
    }
    return (struct vgpu_gl_update) {
        .accepted = texture != 0, .restore_failed = !vgpu_gl_restore(d, saved)};
}

struct vgpu_gl_update vgpu_gl_presenter_clear(struct vgpu_gl_presenter *p,
                                              bool cursor)
{
    return replace_image(p, NULL, cursor);
}

bool vgpu_gl_presenter_present(struct vgpu_gl_presenter *p,
                               int width,
                               int height,
                               const SDL_Rect *cursor)
{
    if (width <= 0 || height <= 0)
        return false;
    struct vgpu_gl_domain *d = p->domain;
    struct vgpu_gl_context *saved = vgpu_gl_current(d);
    if (vgpu_gl_context_make_current(d, p->context))
        return false;
    int drawable_w, drawable_h;
    SDL_GL_GetDrawableSize(p->window, &drawable_w, &drawable_h);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, drawable_w, drawable_h);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(p->program);
    glBindVertexArray(p->vao);
    glActiveTexture(GL_TEXTURE0);
    glDisable(GL_BLEND);
    GLuint primary_texture = p->images[0]
                                 ? vgpu_image_get_view(p->images[0]).texture
                                 : p->uploads[0];
    GLuint cursor_texture = p->images[1]
                                ? vgpu_image_get_view(p->images[1]).texture
                                : p->uploads[1];
    if (primary_texture) {
        glBindTexture(GL_TEXTURE_2D, primary_texture);
        glUniform4f(p->rect_uniform, 0, 0, 1, 1);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
    if (cursor_texture && cursor) {
        /* Plane origin and size are in guest pixels. Before the
         * first primary or after a clear, use the original window size. */
        if (p->primary_width) {
            width = p->primary_width;
            height = p->primary_height;
        }
        glEnable(GL_BLEND);
        glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE,
                            GL_ONE_MINUS_SRC_ALPHA);
        glBindTexture(GL_TEXTURE_2D, cursor_texture);
        glUniform4f(p->rect_uniform, (float) cursor->x / width,
                    (float) cursor->y / height, (float) cursor->w / width,
                    (float) cursor->h / height);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glDisable(GL_BLEND);
    }
    glBindTexture(GL_TEXTURE_2D, 0);
    SDL_GL_SwapWindow(p->window);
    vgpu_gl_restore(d, saved);
    return true;
}

void vgpu_gl_presenter_destroy(struct vgpu_gl_presenter *p)
{
    if (!p)
        return;
    vgpu_image_retire(p->images[0]);
    vgpu_image_retire(p->images[1]);
    struct vgpu_gl_domain *d = p->domain;
    struct vgpu_gl_context *saved = vgpu_gl_current(d);
    if (!vgpu_gl_context_make_current(d, p->context)) {
        glDeleteTextures(2, p->uploads);
        glDeleteVertexArrays(1, &p->vao);
        glDeleteProgram(p->program);
        vgpu_gl_restore(d, saved == p->context ? vgpu_gl_root(d) : saved);
    }
    vgpu_gl_context_destroy(d, p->context);
    free(p);
}
