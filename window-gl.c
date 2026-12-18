#include <stdio.h>
#include <string.h>

#include "vgpu-display-bridge.h"
#include "vgpu-gl.h"
#include "vgpu-renderer.h"
#include "window-sdl.h"

#define CURSOR_PRESENT_INTERVAL_MS 16

/* Only the main thread touches this state. The emulator gets a renderer
 * client handle, never a GL context or a reference to the visible window. */
static struct {
    struct vgpu_gl_domain *domain;
    struct vgpu_renderer *renderer;
    struct vgpu_gl_presenter *presenter;
    uint32_t width, height;
    SDL_Point presented_cursor;
    Uint32 last_cursor_ms;
    bool retry_present;
} frontend;

bool window_update_plane(bool cursor, struct vgpu_display_payload *payload)
{
    struct vgpu_gl_presenter *p = frontend.presenter;
    if (!payload)
        return vgpu_gl_presenter_clear(p, cursor).accepted;
    if (payload->kind == VGPU_DISPLAY_GPU)
        return vgpu_gl_presenter_take_image(p, &payload->image, cursor)
            .accepted;
    return vgpu_gl_presenter_set_cpu(p, &payload->cpu, cursor).accepted;
}

void window_present(const SDL_Rect *cursor, enum window_damage damage)
{
    if (vgpu_gl_domain_failed(frontend.domain)) {
        window_sdl_shutdown();
        return;
    }
    bool dirty = damage == WINDOW_PLANE_CHANGED;
    if (!dirty) {
        bool moved = cursor->w && (cursor->x != frontend.presented_cursor.x ||
                                   cursor->y != frontend.presented_cursor.y);
        if ((!moved && !frontend.retry_present) ||
            (Uint32) (SDL_GetTicks() - frontend.last_cursor_ms) <
                CURSOR_PRESENT_INTERVAL_MS)
            return;
    }

    /* A plane update always includes the latest position. Pace only extra
     * cursor swaps and retries, never move the deadline on incoming motion. */
    frontend.retry_present = !vgpu_gl_presenter_present(
        frontend.presenter, frontend.width, frontend.height, cursor);
    if (!frontend.retry_present)
        frontend.presented_cursor = (SDL_Point) {cursor->x, cursor->y};
    if (!dirty || frontend.retry_present)
        frontend.last_cursor_ms = SDL_GetTicks();
    if (vgpu_gl_domain_failed(frontend.domain))
        window_sdl_shutdown();
}

static void window_cleanup_virgl(void)
{
    /* Pre-thread unwind and post-join teardown never enqueue renderer work.
     * Retire the presenter's images and queued payloads before the root. */
    vgpu_gl_presenter_destroy(frontend.presenter);
    window_sdl_close();
    vgpu_renderer_destroy(frontend.renderer);
    vgpu_gl_domain_destroy(frontend.domain);
    memset(&frontend, 0, sizeof(frontend));
}

static struct window_result window_init_virgl(bool headless,
                                              uint32_t width,
                                              uint32_t height)
{
    /* A headless guest still requires a functioning renderer. Only failure
     * of the visible window can fall back to running without presentation. */
    frontend.domain = vgpu_gl_domain_create();
    if (!frontend.domain) {
        fprintf(stderr, "Failed to initialize GL graphics domain: %s\n",
                SDL_GetError());
        return (struct window_result) {0};
    }
    frontend.renderer = vgpu_renderer_create(frontend.domain);
    if (!frontend.renderer) {
        fprintf(stderr, "Failed to initialize VirGL renderer\n");
        goto fail;
    }
    if (!headless) {
        SDL_Window *window = window_sdl_open(width, height, SDL_WINDOW_OPENGL);
        if (window) {
            frontend.presenter =
                vgpu_gl_presenter_create(frontend.domain, window);
            if (!frontend.presenter) {
                fprintf(stderr, "Failed to initialize GL presenter: %s\n",
                        SDL_GetError());
                window_sdl_close();
            }
        }
    }
    if (frontend.presenter) {
        frontend.width = width;
        frontend.height = height;
        frontend.last_cursor_ms = SDL_GetTicks() - CURSOR_PRESENT_INTERVAL_MS;
        window_present(&(SDL_Rect) {0}, WINDOW_PLANE_CHANGED);
    } else {
        if (!headless)
            fprintf(stderr, "Running in headless mode.\n");
        vgpu_display_set_unavailable();
    }
    if (vgpu_gl_domain_failed(frontend.domain))
        goto fail;
    return (struct window_result) {.ok = true, .gpu = frontend.renderer};
fail:
    window_cleanup_virgl();
    return (struct window_result) {0};
}

static void window_main_loop_virgl(void)
{
    /* A close requests cancellation. Acknowledge SHUTDOWN and wait for the
     * emulator to detach before returning to the thread join in main. */
    struct vgpu_renderer *renderer = frontend.renderer;
    while (!vgpu_renderer_client_done(renderer)) {
        if (!window_sdl_is_closed())
            window_sdl_step(false);
        if (window_sdl_is_closed())
            vgpu_renderer_request_stop(renderer);
        if (!vgpu_renderer_service(renderer))
            window_sdl_shutdown();
        vgpu_gl_collect_retired(frontend.domain);
    }
}

const struct window_backend g_window = {
    .window_init = window_init_virgl,
    .window_main_loop = window_main_loop_virgl,
    .window_shutdown = window_sdl_shutdown,
    .window_cleanup = window_cleanup_virgl,
    .window_is_closed = window_sdl_is_closed,
    .window_set_wake_fd = window_sdl_set_wake_fd,
    .window_wake_backend = window_sdl_wake_backend,
#if SEMU_HAS(VIRTIOINPUT)
    .window_set_mouse_grab = window_sdl_set_mouse_grab,
    .window_is_mouse_grabbed = window_sdl_is_mouse_grabbed,
#endif
};
