#pragma once

#include <stdbool.h>
#include <stdint.h>

#if SEMU_HAS(VIRTIOINPUT) || SEMU_HAS(VIRTIOGPU)

struct vgpu_renderer;
struct window_result {
    bool ok;
    /* The GPU client may borrow this handle until window_cleanup(). An
     * input-only or software frontend has no renderer to lend. */
    struct vgpu_renderer *gpu;
};

struct window_backend {
    /* Main thread, before guest execution. Headless suppresses the visible
     * window, but the backend may still need a working graphics runtime.
     * Failure leaves no frontend for the caller to clean up. */
    struct window_result (*window_init)(bool headless,
                                        uint32_t width,
                                        uint32_t height);
    /* A backend with a main loop runs on main while the emulator runs in a
     * worker. Return only when it is safe for main to join that worker. */
    void (*window_main_loop)(void);
    /* Called from the emulator thread when 'semu_run()' returns, to unblock
     * 'window_main_loop()' so the main thread can proceed to 'pthread_join()'.
     */
    void (*window_shutdown)(void);
    /* Release frontend resources after the emulator producer has stopped, or
     * after initialization fails before the producer starts.
     */
    void (*window_cleanup)(void);
    /* Report a stop request. Safe to call from any thread. */
    bool (*window_is_closed)(void);
    /* Register the write end of the wake pipe used to break the emulator
     * thread out of 'poll(-1)' when the backend queues work for it.
     */
    void (*window_set_wake_fd)(int fd);
    /* Best-effort wakeup hook for the emulator thread. The backend uses this
     * after queuing work such as input events or shutdown requests.
     */
    void (*window_wake_backend)(void);
#if SEMU_HAS(VIRTIOINPUT)
    /* Switch the backend between normal host-pointer mode and grabbed
     * relative-pointer mode. Must be called from the main thread because it
     * touches window-system state directly.
     */
    void (*window_set_mouse_grab)(bool grabbed);
    /* Returns true once the backend currently owns the host mouse grab. */
    bool (*window_is_mouse_grabbed)(void);
#endif /* SEMU_HAS(VIRTIOINPUT) */
};

extern const struct window_backend g_window;
#endif /* SEMU_HAS(VIRTIOINPUT) || SEMU_HAS(VIRTIOGPU) */
