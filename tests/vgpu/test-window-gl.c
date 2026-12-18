#include <SDL.h>
#undef NDEBUG
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "device.h"
#include "riscv_private.h"
#include "window.h"

/* Exercise the same frontend and device boundary as main, including the case
 * where a parked guest is woken by closing the visible window. */
static virtio_gpu_state_t gpu;
static hart_t hart;
static int wake_fd[2] = {-1, -1};

void vm_set_exception(hart_t *vm, uint32_t cause, uint32_t val)
{
    (void) vm;
    (void) cause;
    (void) val;
    abort();
}

static void negotiate(void)
{
#define WR(reg, value) \
    virtio_gpu_write(&hart, &gpu, VIRTIO_##reg * 4, RV_MEM_SW, value)
    WR(Status, 3);
    WR(DriverFeaturesSel, 1);
    WR(DriverFeatures, 1); /* VERSION_1 */
    WR(DriverFeaturesSel, 0);
    WR(DriverFeatures, 1); /* VIRGL */
    WR(Status, 11);
    WR(Status, 15);
    assert(gpu.Status == 15);
#undef WR
}

static void *worker(void *arg)
{
    const char *mode = arg;
    assert(virtio_gpu_service(&gpu, -1) == -1);
    if (strcmp(mode, "inactive")) {
        negotiate();
        int wait = virtio_gpu_service(&gpu, -1);
        assert(wait >= 0 && wait <= 4);
        assert(virtio_gpu_service(&gpu, 0) == 0);
    }
    if (wake_fd[0] >= 0) {
        char byte;
        assert(read(wake_fd[0], &byte, 1) == 1);
        assert(g_window.window_is_closed());
    }
    /* Even if no guest negotiated 3D, main must service the final shutdown. */
    assert(virtio_gpu_finish(&gpu));
    g_window.window_shutdown();
    return NULL;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    bool headless = !strcmp(argv[1], "headless");
    virtio_gpu_init(&gpu);
    virtio_gpu_register_scanout(&gpu, 64, 64);
    struct window_result window = g_window.window_init(headless, 64, 64);
    assert(window.ok && window.gpu);
    assert(virtio_gpu_bind(&gpu, window.gpu));

    SDL_Event event;
    Uint32 visible = 0;
    while (SDL_PollEvent(&event))
        if (event.type == SDL_WINDOWEVENT &&
            event.window.event == SDL_WINDOWEVENT_SHOWN)
            visible = event.window.windowID;
    assert(headless == !visible);

    if (!strcmp(argv[1], "abort")) {
        /* No worker or service loop exists to acknowledge an RPC. */
        virtio_gpu_abort_start(&gpu);
    } else {
        if (!strcmp(argv[1], "close")) {
            assert(pipe(wake_fd) == 0);
            g_window.window_set_wake_fd(wake_fd[1]);
            SDL_Event close_event = {
                .window = {.type = SDL_WINDOWEVENT,
                           .windowID = visible,
                           .event = SDL_WINDOWEVENT_CLOSE}};
            assert(SDL_PushEvent(&close_event) == 1);
        }
        pthread_t thread;
        assert(!pthread_create(&thread, NULL, worker, argv[1]));
        g_window.window_main_loop();
        assert(!pthread_join(thread, NULL));
        if (wake_fd[0] >= 0) {
            g_window.window_set_wake_fd(-1);
            close(wake_fd[0]);
            close(wake_fd[1]);
        }
    }
    g_window.window_cleanup();
    assert(!SDL_WasInit(SDL_INIT_VIDEO));
    printf("PASS VirGL frontend lifecycle (%s)\n", argv[1]);
}
