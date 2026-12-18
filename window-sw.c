#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "window-sdl.h"
#if SEMU_HAS(VIRTIOGPU)
#include "vgpu-display-bridge.h"
#endif

static bool video_ready;

#if SEMU_HAS(VIRTIOGPU)
/* SDL-owned retained state for a single plane. Textures live only on the SDL
 * thread and are updated from immutable CPU-frame display resources.
 */
struct sdl_plane_info {
    uint32_t width;
    uint32_t height;
    uint32_t sdl_format;
    bool alpha_blend;
    SDL_Texture *texture;
};

static SDL_Renderer *renderer;
static struct sdl_plane_info primary_plane, cursor_plane;

static bool vgpu_format_to_sdl_format(enum virtio_gpu_formats virtio_gpu_format,
                                      uint32_t *sdl_format)
{
    switch (virtio_gpu_format) {
    case VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM:
        *sdl_format = SDL_PIXELFORMAT_ARGB8888;
        return true;
    case VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM:
        *sdl_format = SDL_PIXELFORMAT_XRGB8888;
        return true;
    case VIRTIO_GPU_FORMAT_A8R8G8B8_UNORM:
        *sdl_format = SDL_PIXELFORMAT_BGRA8888;
        return true;
    case VIRTIO_GPU_FORMAT_X8R8G8B8_UNORM:
        *sdl_format = SDL_PIXELFORMAT_BGRX8888;
        return true;
    case VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM:
        *sdl_format = SDL_PIXELFORMAT_ABGR8888;
        return true;
    case VIRTIO_GPU_FORMAT_X8B8G8R8_UNORM:
        *sdl_format = SDL_PIXELFORMAT_RGBX8888;
        return true;
    case VIRTIO_GPU_FORMAT_A8B8G8R8_UNORM:
        *sdl_format = SDL_PIXELFORMAT_RGBA8888;
        return true;
    case VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM:
        *sdl_format = SDL_PIXELFORMAT_XBGR8888;
        return true;
    default:
        return false;
    }
}

static void sdl_plane_info_reset(struct sdl_plane_info *plane)
{
    bool alpha_blend = plane->alpha_blend;
    if (plane->texture)
        SDL_DestroyTexture(plane->texture);
    memset(plane, 0, sizeof(*plane));
    plane->alpha_blend = alpha_blend;
}

static bool sdl_plane_info_get_sdl_format(
    const struct sdl_plane_info *plane,
    const struct vgpu_display_payload *payload,
    uint32_t *sdl_format)
{
    /* The plane keeps its SDL objects across frames, but the payload format is
     * still per-update data. Resolve the incoming VirtIO-GPU format first,
     * then adjust it below if this plane requires alpha.
     */
    const struct vgpu_display_cpu_payload *frame = &payload->cpu;
    if (!vgpu_format_to_sdl_format(frame->format, sdl_format)) {
        fprintf(stderr, "%s(): invalid resource format %u\n", __func__,
                (uint32_t) frame->format);
        return false;
    }

    /* Cursor textures need an alpha-capable SDL format. If the incoming format
     * is an XRGB/XBGR/BGRX/RGBX variant, switch to the matching alpha version
     * so the high byte is preserved as transparency instead of being ignored.
     */
    if (plane->alpha_blend) {
        switch (*sdl_format) {
        case SDL_PIXELFORMAT_XRGB8888:
            *sdl_format = SDL_PIXELFORMAT_ARGB8888;
            break;
        case SDL_PIXELFORMAT_BGRX8888:
            *sdl_format = SDL_PIXELFORMAT_BGRA8888;
            break;
        case SDL_PIXELFORMAT_RGBX8888:
            *sdl_format = SDL_PIXELFORMAT_RGBA8888;
            break;
        case SDL_PIXELFORMAT_XBGR8888:
            *sdl_format = SDL_PIXELFORMAT_ABGR8888;
            break;
        default:
            break;
        }
    }

    return true;
}

static SDL_Texture *sdl_plane_info_create_texture(
    SDL_Renderer *renderer,
    const struct sdl_plane_info *plane,
    const struct vgpu_display_cpu_payload *frame,
    uint32_t sdl_format)
{
    SDL_Texture *texture =
        SDL_CreateTexture(renderer, sdl_format, SDL_TEXTUREACCESS_STREAMING,
                          frame->width, frame->height);
    if (!texture) {
        fprintf(stderr, "%s(): failed to create texture: %s\n", __func__,
                SDL_GetError());
        return NULL;
    }

    if (plane->alpha_blend) {
        if (SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND) < 0) {
            fprintf(stderr, "%s(): failed to enable texture blending: %s\n",
                    __func__, SDL_GetError());
        }
    }

    return texture;
}

static bool sdl_plane_info_update_texture(
    SDL_Renderer *renderer,
    struct sdl_plane_info *plane,
    const struct vgpu_display_payload *payload,
    const char *plane_name)
{
    const struct vgpu_display_cpu_payload *frame = &payload->cpu;
    uint32_t sdl_format;
    if (!sdl_plane_info_get_sdl_format(plane, payload, &sdl_format))
        return false;

    bool reuse_texture = plane->texture && plane->width == frame->width &&
                         plane->height == frame->height &&
                         plane->sdl_format == sdl_format;
    SDL_Texture *texture = plane->texture;

    if (!reuse_texture) {
        texture =
            sdl_plane_info_create_texture(renderer, plane, frame, sdl_format);
        if (!texture)
            return false;
    }

    /* Keep the retained plane state unchanged until the new pixels are known
     * to be uploaded successfully.
     */
    if (SDL_UpdateTexture(texture, NULL, frame->pixels, frame->stride) != 0) {
        fprintf(stderr, "%s(): failed to update %s texture: %s\n", __func__,
                plane_name, SDL_GetError());
        if (!reuse_texture)
            SDL_DestroyTexture(texture);
        return false;
    }

    if (!reuse_texture) {
        if (plane->texture)
            SDL_DestroyTexture(plane->texture);
        plane->texture = texture;
    }
    plane->width = frame->width;
    plane->height = frame->height;
    plane->sdl_format = sdl_format;
    return true;
}

bool window_update_plane(bool cursor, struct vgpu_display_payload *payload)
{
    struct sdl_plane_info *plane = cursor ? &cursor_plane : &primary_plane;
    if (!payload) {
        sdl_plane_info_reset(plane);
        return true;
    }
    return sdl_plane_info_update_texture(renderer, plane, payload,
                                         cursor ? "cursor" : "primary");
}

void window_present(const SDL_Rect *cursor, enum window_damage damage)
{
    if (damage == WINDOW_UNCHANGED)
        return;
    SDL_RenderClear(renderer);
    if (primary_plane.texture)
        SDL_RenderCopy(renderer, primary_plane.texture, NULL, NULL);
    /* Reject fully offscreen extremes before SDL computes rectangle ends. */
    if (cursor && cursor_plane.texture && cursor->x > -cursor->w &&
        cursor->y > -cursor->h && cursor->x <= INT_MAX - cursor->w &&
        cursor->y <= INT_MAX - cursor->h)
        SDL_RenderCopy(renderer, cursor_plane.texture, NULL, cursor);
    SDL_RenderPresent(renderer);
}
#endif

static void window_cleanup_sw(void)
{
#if SEMU_HAS(VIRTIOGPU)
    sdl_plane_info_reset(&primary_plane);
    sdl_plane_info_reset(&cursor_plane);
    if (renderer)
        SDL_DestroyRenderer(renderer);
    renderer = NULL;
#endif
    window_sdl_close();
    if (video_ready)
        SDL_Quit();
    video_ready = false;
}

static struct window_result window_init_sw(bool headless,
                                           uint32_t width,
                                           uint32_t height)
{
    if (headless)
        goto unavailable;
    if (SDL_Init(SDL_INIT_VIDEO) < 0) {
        fprintf(stderr, "Failed to initialize SDL: %s\n", SDL_GetError());
        goto unavailable;
    }
    video_ready = true;

    SDL_Window *window = window_sdl_open(width, height, 0);
    if (!window)
        goto unavailable;
#if SEMU_HAS(VIRTIOGPU)
    renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED);
    if (!renderer) {
        fprintf(stderr, "Trying software renderer: %s\n", SDL_GetError());
        renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);
    }
    if (!renderer) {
        fprintf(stderr, "Failed to create SDL renderer: %s\n", SDL_GetError());
        goto unavailable;
    }
    cursor_plane.alpha_blend = true;
    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
    window_present(NULL, WINDOW_PLANE_CHANGED);
#endif
    return (struct window_result) {.ok = true};

unavailable:
    if (!headless)
        fprintf(stderr, "Running in headless mode.\n");
    window_cleanup_sw();
#if SEMU_HAS(VIRTIOGPU)
    vgpu_display_set_unavailable();
#endif
    return (struct window_result) {.ok = true};
}

static void window_main_loop_sw(void)
{
    while (!window_sdl_is_closed()) {
        if (video_ready)
            window_sdl_step(true);
        else
            usleep(10000);
    }
}

const struct window_backend g_window = {
    .window_init = window_init_sw,
    .window_main_loop = window_main_loop_sw,
    .window_shutdown = window_sdl_shutdown,
    .window_cleanup = window_cleanup_sw,
    .window_is_closed = window_sdl_is_closed,
    .window_set_wake_fd = window_sdl_set_wake_fd,
    .window_wake_backend = window_sdl_wake_backend,
#if SEMU_HAS(VIRTIOINPUT)
    .window_set_mouse_grab = window_sdl_set_mouse_grab,
    .window_is_mouse_grabbed = window_sdl_is_mouse_grabbed,
#endif
};
