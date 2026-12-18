#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#include "window-sdl.h"
#if SEMU_HAS(VIRTIOINPUT)
#include "virtio-input-event.h"

/* Use a millisecond clock and emulate a grab on SDL's dummy driver. */
static Uint64 now;
Uint64 __wrap_SDL_GetPerformanceFrequency(void)
{
    return 1000;
}

Uint64 __wrap_SDL_GetPerformanceCounter(void)
{
    return now;
}

int __wrap_SDL_SetRelativeMouseMode(SDL_bool enabled)
{
    (void) enabled;
    return 0;
}

static void move(int dx)
{
    SDL_Event e = {.motion = {.type = SDL_MOUSEMOTION, .xrel = dx}};
    assert(SDL_PushEvent(&e) == 1);
}

static void expect_motion(int dx)
{
    struct vinput_cmd cmd;
    assert(vinput_pop_cmd(VINPUT_MOUSE_ID, &cmd));
    assert(cmd.type == VINPUT_CMD_MOUSE_MOTION && cmd.u.mouse_motion.dx == dx);
}

static void test_motion(void)
{
    struct vinput_cmd cmd;
    window_sdl_set_mouse_grab(true);
    SDL_FlushEvents(SDL_FIRSTEVENT, SDL_LASTEVENT);
    move(1);
    move(2);
    move(3);
    window_sdl_step(false);
    expect_motion(1);
    now = 1;
    window_sdl_step(false);
    assert(!vinput_pop_cmd(VINPUT_MOUSE_ID, &cmd));
    now = 2;
    window_sdl_step(false);
    expect_motion(5); /* No new event was needed to flush the tail. */

    move(4);
    move(-4);
    window_sdl_step(false);
    expect_motion(4); /* A turn must not cancel earlier movement. */
    vinput_reset_host_events(VINPUT_MOUSE_ID);
    now += 2;
    window_sdl_step(false);
    assert(!vinput_pop_cmd(VINPUT_MOUSE_ID, &cmd));
    window_sdl_set_mouse_grab(false);
}
#endif

#if SEMU_HAS(VIRTIOGPU)
#include "vgpu-display-bridge.h"

static unsigned swaps;
static uint8_t pixels[8][8][4];

void __real_SDL_RenderPresent(SDL_Renderer *renderer);
void __wrap_SDL_RenderPresent(SDL_Renderer *renderer)
{
    int width, height;
    assert(SDL_GetRendererOutputSize(renderer, &width, &height) == 0);
    assert(width == 8 && height == 8);
    assert(SDL_RenderReadPixels(renderer, NULL, SDL_PIXELFORMAT_RGBA32, pixels,
                                sizeof(pixels[0])) == 0);
    swaps++;
    __real_SDL_RenderPresent(renderer);
}

static struct vgpu_display_payload *tile(unsigned channel)
{
    struct vgpu_display_payload *p = calloc(1, sizeof(*p) + 16);
    assert(p);
    p->cpu = (struct vgpu_display_cpu_payload) {
        .format = VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM,
        .width = 2,
        .height = 2,
        .stride = 8,
        .bits_per_pixel = 32,
        .pixels = (uint8_t *) (p + 1),
    };
    for (unsigned i = 0; i < 4; ++i) {
        p->cpu.pixels[i * 4 + channel] = 255;
        p->cpu.pixels[i * 4 + 3] = 255;
    }
    return p;
}

static void test_planes(void)
{
    /* An undisplayed scanout cannot replace the visible plane. */
    vgpu_display_set_scanout_count(2);
    assert(vgpu_display_publish_primary_set(1, tile(0)));
    window_sdl_step(false);
    assert(swaps == 1);
    assert(vgpu_display_publish_primary_set(0, tile(2)));
    /* Red origin at (3,4), green hotspot at the pointer (4,5). */
    struct vgpu_display_payload *shape = tile(0);
    shape->cpu.pixels[12] = 0;
    shape->cpu.pixels[13] = 255;
    assert(vgpu_display_publish_cursor_set(0, shape, 3, 4, 1, 1));
    window_sdl_step(false);
    assert(swaps == 2 && pixels[4][3][0] == 255 && pixels[5][4][1] == 255);
    assert(pixels[3][2][2] == 255);
    assert(vgpu_display_publish_cursor_move(0, -1, -1));
    window_sdl_step(false);
    assert(swaps == 3 && pixels[4][3][2] == 255 && pixels[0][0][1] == 255);
    assert(vgpu_display_publish_cursor_move(0, INT32_MIN, 0));
    window_sdl_step(false);
    assert(swaps == 4 && pixels[0][0][2] == 255);
    assert(vgpu_display_publish_cursor_move(0, 0, INT32_MAX));
    window_sdl_step(false);
    assert(swaps == 5 && pixels[0][0][2] == 255);
    assert(vgpu_display_publish_cursor_move(0, 6, 7));
    window_sdl_step(false);
    assert(swaps == 6 && pixels[7][6][0] == 255);
    /* Reject the image, but preserve a subsequent MOVE of the old one. */
    for (unsigned move = 0; move < 2; move++) {
        struct vgpu_display_payload *bad = tile(1);
        bad->cpu.format = 0;
        assert(vgpu_display_publish_cursor_set(0, bad, 4, 2, 0, 0));
        if (move)
            assert(vgpu_display_publish_cursor_move(0, 1, 2));
        window_sdl_step(false);
        assert(swaps == 6 + move);
    }
    assert(pixels[7][6][2] == 255 && pixels[2][1][0] == 255);
    vgpu_display_publish_cursor_clear(0);
    window_sdl_step(false);
    assert(swaps == 8 && pixels[2][1][2] == 255);
    window_sdl_step(false);
    assert(swaps == 8);
}
#endif

int main(void)
{
#if SEMU_HAS(VIRTIOINPUT)
    unsetenv("SEMU_MOUSE_HZ");
#endif
    struct window_result result = g_window.window_init(false, 8, 8);
    assert(result.ok && !result.gpu && SDL_WasInit(SDL_INIT_VIDEO));
#if SEMU_HAS(VIRTIOGPU)
    test_planes();
#endif
#if SEMU_HAS(VIRTIOINPUT)
    test_motion();
    SDL_Event key = {
        .key = {.type = SDL_KEYDOWN, .keysym = {.scancode = SDL_SCANCODE_A}}};
    assert(SDL_PushEvent(&key) == 1);
#endif
    SDL_Event quit = {.type = SDL_QUIT};
    assert(SDL_PushEvent(&quit) == 1);
    g_window.window_main_loop();
    assert(g_window.window_is_closed());
#if SEMU_HAS(VIRTIOINPUT)
    struct vinput_cmd cmd;
    assert(vinput_pop_cmd(VINPUT_KEYBOARD_ID, &cmd));
    assert(cmd.type == VINPUT_CMD_KEYBOARD_KEY && cmd.u.keyboard_key.value);
#endif
    g_window.window_cleanup();
    assert(!SDL_WasInit(SDL_INIT_VIDEO));
    result = g_window.window_init(true, 8, 8);
    assert(result.ok && !result.gpu && !SDL_WasInit(SDL_INIT_VIDEO));
    g_window.window_cleanup();
    printf("PASS software frontend with VIRTIOGPU=%d VIRTIOINPUT=%d\n",
           SEMU_FEATURE_VIRTIOGPU, SEMU_FEATURE_VIRTIOINPUT);
    return 0;
}
