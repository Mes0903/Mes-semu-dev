#include <limits.h>
#include <stdio.h>
#include <unistd.h>

#include "window-sdl.h"
#if SEMU_HAS(VIRTIOGPU)
#include "vgpu-display-bridge.h"
#endif

#define SDL_EVENT_BURST_LIMIT 64U
#define SDL_EVENT_WAIT_TIMEOUT_MS 1

/* semu currently materializes only scanout 0. The same window is the grab
 * target in an input-only build. A hidden graphics root never owns input. */
static SDL_Window *visible;
static int wake_write_fd = -1;
static bool should_exit;

SDL_Window *window_sdl_open(uint32_t width, uint32_t height, Uint32 flags)
{
#if SEMU_HAS(VIRTIOINPUT)
    vinput_init_motion();
#endif
    visible = SDL_CreateWindow("semu", SDL_WINDOWPOS_UNDEFINED,
                               SDL_WINDOWPOS_UNDEFINED, width, height,
                               SDL_WINDOW_SHOWN | flags);
    if (!visible)
        fprintf(stderr, "Failed to create SDL window: %s\n", SDL_GetError());
    return visible;
}

void window_sdl_set_wake_fd(int fd)
{
    wake_write_fd = fd;
}

void window_sdl_wake_backend(void)
{
    if (wake_write_fd >= 0) {
        char byte = 1;
        /* Best-effort wakeup: the pipe is non-blocking, and the byte value has
         * no meaning beyond making the read end readable.
         */
        ssize_t bytes_written = write(wake_write_fd, &byte, 1);
        (void) bytes_written;
    }
}

void window_sdl_shutdown(void)
{
    __atomic_store_n(&should_exit, true, __ATOMIC_RELAXED);
    window_sdl_wake_backend();
}

bool window_sdl_is_closed(void)
{
    return __atomic_load_n(&should_exit, __ATOMIC_RELAXED);
}

#if SEMU_HAS(VIRTIOINPUT)
static bool mouse_grabbed;

void window_sdl_set_mouse_grab(bool grabbed)
{
    if (!visible || mouse_grabbed == grabbed)
        return;

    if (grabbed) {
        if (SDL_SetRelativeMouseMode(SDL_TRUE) < 0) {
            fprintf(stderr, "Failed to enable relative mouse mode: %s\n",
                    SDL_GetError());
            return;
        }
        SDL_SetWindowGrab(visible, SDL_TRUE);
        SDL_ShowCursor(SDL_DISABLE);
    } else {
        SDL_SetWindowGrab(visible, SDL_FALSE);
        SDL_SetRelativeMouseMode(SDL_FALSE);
        SDL_ShowCursor(SDL_ENABLE);
    }

    mouse_grabbed = grabbed;
}

bool window_sdl_is_mouse_grabbed(void)
{
    return mouse_grabbed;
}
#endif

#if SEMU_HAS(VIRTIOGPU)
static SDL_Rect cursor;

static bool cursor_set(const struct vgpu_display_cmd *cmd)
{
    struct vgpu_display_payload *payload = cmd->u.cursor_set.payload;
    uint32_t width = vgpu_display_payload_width(payload);
    uint32_t height = vgpu_display_payload_height(payload);
    if (width > INT_MAX || height > INT_MAX ||
        !window_update_plane(true, payload))
        return false;
    cursor = (SDL_Rect) {cmd->u.cursor_set.x, cmd->u.cursor_set.y, (int) width,
                         (int) height};
    return true;
}

static enum window_damage cursor_move(int32_t x, int32_t y)
{
    cursor.x = x;
    cursor.y = y;
    return WINDOW_CURSOR_MOVED;
}

static enum window_damage apply_cmd(const struct vgpu_display_cmd *cmd)
{
    if (cmd->scanout_id != 0)
        return WINDOW_UNCHANGED;

    switch (cmd->type) {
    case VGPU_DISPLAY_CMD_PRIMARY_CLEAR:
        if (window_update_plane(false, NULL))
            return WINDOW_PLANE_CHANGED;
        break;
    case VGPU_DISPLAY_CMD_CURSOR_CLEAR:
        if (window_update_plane(true, NULL)) {
            cursor = (SDL_Rect) {0};
            return WINDOW_PLANE_CHANGED;
        }
        break;
    case VGPU_DISPLAY_CMD_PRIMARY_SET:
        if (window_update_plane(false, cmd->u.primary_set.payload))
            return WINDOW_PLANE_CHANGED;
        break;
    case VGPU_DISPLAY_CMD_CURSOR_SET:
        if (cursor_set(cmd))
            return WINDOW_PLANE_CHANGED;
        if (cmd->u.cursor_set.moved)
            return cursor_move(cmd->u.cursor_set.x, cmd->u.cursor_set.y);
        break;
    case VGPU_DISPLAY_CMD_CURSOR_MOVE:
        return cursor_move(cmd->u.cursor_move.x, cmd->u.cursor_move.y);
    }
    return WINDOW_UNCHANGED;
}

static void drain_display_queue(void)
{
    enum window_damage damage = WINDOW_UNCHANGED;
    struct vgpu_display_cmd cmd;
    while (vgpu_display_pop_cmd(&cmd)) {
        enum window_damage change = apply_cmd(&cmd);
        if (change > damage)
            damage = change;
        vgpu_display_release_cmd(&cmd);
    }
    window_present(&cursor, damage);
}
#endif

void window_sdl_step(bool wait)
{
    if (!visible)
        return;

    SDL_Event e;
    /* The software loop can sleep for one event. A renderer service loop
     * already has its own wait and must regain control under continuous input.
     */
    if (wait ? SDL_WaitEventTimeout(&e, SDL_EVENT_WAIT_TIMEOUT_MS)
             : SDL_PollEvent(&e)) {
        uint32_t processed = 0;
        do {
            /* A hidden GL root may keep SDL from sending SDL_QUIT when the
             * user closes the visible window. */
            if (e.type == SDL_QUIT ||
                (e.type == SDL_WINDOWEVENT &&
                 e.window.event == SDL_WINDOWEVENT_CLOSE &&
                 e.window.windowID == SDL_GetWindowID(visible))) {
#if SEMU_HAS(VIRTIOINPUT)
                vinput_flush_motion(true);
#endif
                window_sdl_shutdown();
                return;
            }
#if SEMU_HAS(VIRTIOINPUT)
            vinput_handle_event(&e);
#endif
        } while (++processed < SDL_EVENT_BURST_LIMIT && SDL_PollEvent(&e));
    }

#if SEMU_HAS(VIRTIOINPUT)
    /* Service the tail on an idle step, even without a later input event. */
    vinput_flush_motion(false);
#endif
#if SEMU_HAS(VIRTIOGPU)
    drain_display_queue();
#endif
}

void window_sdl_close(void)
{
#if SEMU_HAS(VIRTIOINPUT)
    window_sdl_set_mouse_grab(false);
#endif
    wake_write_fd = -1;
#if SEMU_HAS(VIRTIOGPU)
    struct vgpu_display_cmd cmd;
    while (vgpu_display_pop_cmd(&cmd))
        vgpu_display_release_cmd(&cmd);
    cursor = (SDL_Rect) {0};
#endif
    if (visible)
        SDL_DestroyWindow(visible);
    visible = NULL;
    should_exit = false;
}
