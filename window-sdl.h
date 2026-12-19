#pragma once

#include <SDL.h>
#include "window.h"

/* Private to the SDL frontend. The selected backend owns video initialization
 * and its presenter. The common event loop owns the visible window. */
SDL_Window *window_sdl_open(uint32_t width, uint32_t height, Uint32 flags);
void window_sdl_close(void);
void window_sdl_step(bool wait);
void window_sdl_shutdown(void);
bool window_sdl_is_closed(void);
void window_sdl_set_wake_fd(int fd);
void window_sdl_wake_backend(void);

#if SEMU_HAS(VIRTIOINPUT)
void window_sdl_set_mouse_grab(bool grabbed);
bool window_sdl_is_mouse_grabbed(void);
/* The SDL thread starts a new stream per window. Service pending motion
 * even on idle steps, and force delivery before closing the window. */
void vinput_init_motion(void);
void vinput_flush_motion(bool force);
void vinput_handle_event(const SDL_Event *event);
#endif

#if SEMU_HAS(VIRTIOGPU)
struct vgpu_display_payload;
/* Changes accumulate over a batch. A plane update takes precedence over a
 * cursor move. A presenter may retry a previous swap on an idle step. */
enum window_damage {
    WINDOW_UNCHANGED,
    WINDOW_CURSOR_MOVED,
    WINDOW_PLANE_CHANGED,
};

/* A NULL payload clears the plane. Replace the cursor image and size
 * only after an accepted update. A later MOVE can still reposition the
 * previous image if the backend rejects the replacement. */
bool window_update_plane(bool cursor, struct vgpu_display_payload *payload);
void window_present(const SDL_Rect *cursor, enum window_damage damage);
#endif
