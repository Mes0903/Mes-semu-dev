#include <SDL.h>
#undef NDEBUG
#include <assert.h>
#include <epoxy/gl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "riscv_private.h"
#include "vgpu-display-bridge.h"
#include "vgpu-gl.h"
#include "vgpu-renderer.h"
#include "virtio-gpu.h"

/* Use one packed guest pixel with distinct channels, including alpha. */
enum { SIDE = 64, FRAME_SIZE = SIDE * SIDE * 4, LAST_X = 4 };
enum { REQUEST = 4096, RESPONSE = 8192, BACKING = 16384 };
static const struct {
    uint32_t format;
    uint8_t wire[4];
    bool opaque;
} cases[] = {
    {VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM, {79, 131, 255, 97}, false},
    {VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM, {79, 131, 255, 97}, true},
    {VIRTIO_GPU_FORMAT_A8R8G8B8_UNORM, {97, 255, 131, 79}, false},
    {VIRTIO_GPU_FORMAT_X8R8G8B8_UNORM, {97, 255, 131, 79}, true},
    {VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM, {255, 131, 79, 97}, false},
    {VIRTIO_GPU_FORMAT_X8B8G8R8_UNORM, {97, 79, 131, 255}, true},
    {VIRTIO_GPU_FORMAT_A8B8G8R8_UNORM, {97, 79, 131, 255}, false},
    {VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM, {255, 131, 79, 97}, true},
};

/* The renderer keeps servicing GPU commands even while display consumption
 * is paused. This lets the guest change backing before the first swap. */
enum frame { IDLE, SOFTWARE_CURSOR, PRIMARY, CURSOR };
static atomic_int requested;
static unsigned swaps;
static hart_t hart;
static uint32_t ram[(BACKING + FRAME_SIZE) / sizeof(uint32_t)];
static virtio_gpu_state_t gpu = {.ram = ram};

/* All MMIO accesses below must complete without trapping. */
void vm_set_exception(hart_t *hart, uint32_t cause, uint32_t value)
{
    (void) hart;
    fprintf(stderr, "Unexpected GPU MMIO trap %u at %#x\n", cause, value);
    abort();
}

static void write_reg(uint32_t reg, uint32_t value)
{
    virtio_gpu_write(&hart, &gpu, reg * 4, RV_MEM_SW, value);
}

static uint32_t capsets(void)
{
    uint32_t count = UINT32_MAX;
    uint32_t offset =
        VIRTIO_Config * 4 + offsetof(struct virtio_gpu_config, num_capsets);
    virtio_gpu_read(&hart, &gpu, offset, RV_MEM_LW, &count);
    return count;
}

static void negotiate(bool virgl)
{
    memset(ram, 0, sizeof(ram));
    write_reg(VIRTIO_Status, 3); /* ACKNOWLEDGE | DRIVER */
    write_reg(VIRTIO_DriverFeaturesSel, 0);
    write_reg(VIRTIO_DriverFeatures, virgl ? 1U : 0U);
    write_reg(VIRTIO_DriverFeaturesSel, 1);
    write_reg(VIRTIO_DriverFeatures, 1); /* VERSION_1 */
    write_reg(VIRTIO_Status, 3 | VIRTIO_GPU_STATUS_FEATURES_OK);
    assert(gpu.Status & VIRTIO_GPU_STATUS_FEATURES_OK);
    assert(vgpu_virgl_active(&gpu) == virgl);
    assert((capsets() > 0) == virgl);
    for (unsigned i = 0; i < 2; i++) {
        write_reg(VIRTIO_QueueSel, i);
        write_reg(VIRTIO_QueueNum, 8);
        write_reg(VIRTIO_QueueDescLow, i * 2048);
        write_reg(VIRTIO_QueueDriverLow, i * 2048 + 512);
        write_reg(VIRTIO_QueueDeviceLow, i * 2048 + 1024);
        write_reg(VIRTIO_QueueReady, 1);
    }
    write_reg(VIRTIO_Status, gpu.Status | VIRTIO_STATUS__DRIVER_OK);
}

static void display(enum frame frame)
{
    atomic_store(&requested, frame);
    while (atomic_load(&requested) != IDLE)
        SDL_Delay(1);
}

/* Use one chain per queue. A normal cursor update has no reply buffer. */
static uint32_t submit(const void *request, size_t size)
{
    struct virtio_gpu_ctrl_hdr hdr, reply;
    memcpy(&hdr, request, sizeof(hdr));
    unsigned index = hdr.type == VIRTIO_GPU_CMD_UPDATE_CURSOR;
    bool respond = !index || (hdr.flags & VIRTIO_GPU_FLAG_FENCE);
    virtio_gpu_queue_t *q = &gpu.queues[index];
    struct virtq_desc d[] = {
        {REQUEST, size, respond ? VIRTIO_DESC_F_NEXT : 0, 1},
        {RESPONSE, sizeof(reply), VIRTIO_DESC_F_WRITE, 0},
    };
    memcpy(&ram[q->QueueDesc], d, sizeof(d));
    memcpy(ram + REQUEST / 4, request, size);
    memset(ram + RESPONSE / 4, 0, sizeof(reply));
    unsigned used = ram[q->QueueUsed] >> 16;
    ram[q->QueueAvail] += 1U << 16;
    write_reg(VIRTIO_QueueNotify, index);
    assert(!(gpu.Status & VIRTIO_STATUS__DEVICE_NEEDS_RESET));
    if (hdr.type == VIRTIO_GPU_CMD_SUBMIT_3D) {
        /* The fence reply must use the original descriptors after POLL. */
        assert(ram[q->QueueUsed] >> 16 == used);
        d[1].addr += 256;
        memcpy(&ram[q->QueueDesc], d, sizeof(d));
        memset(ram + REQUEST / 4, 0, size);
    }
    while (ram[q->QueueUsed] >> 16 == used) {
        SDL_Delay(1);
        virtio_gpu_service(&gpu, 0);
        assert(!(gpu.Status & VIRTIO_STATUS__DEVICE_NEEDS_RESET));
    }
    assert(ram[q->QueueUsed] >> 16 == used + 1);
    uint32_t len = ram[q->QueueUsed + 2 + 2 * (used % q->QueueNum)];
    if (!respond) {
        assert(!len);
        return 0;
    }
    assert(len == sizeof(reply));
    memcpy(&reply, ram + RESPONSE / 4, sizeof(reply));
    assert(reply.flags == hdr.flags && reply.fence_id == hdr.fence_id);
    return reply.type;
}

#define OK(req) assert(submit(&(req), sizeof(req)) == VIRTIO_GPU_RESP_OK_NODATA)

static void test_software_cursor(void)
{
    negotiate(false);
    struct virtio_gpu_res_create_2d create = {
        .hdr.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_2D,
        .resource_id = 1,
        .width = SIDE,
        .height = SIDE,
        .format = VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM};
    OK(create);
    /* A guest can use the software backend with the GL frontend. */
    while (vgpu_display_can_publish_primary()) {
        struct vgpu_display_payload *p = calloc(1, sizeof(*p));
        assert(p && vgpu_display_publish_primary_set(0, p));
    }
    struct virtio_gpu_update_cursor cursor = {
        .hdr.type = VIRTIO_GPU_CMD_UPDATE_CURSOR, .resource_id = 1};
    assert(!submit(&cursor, sizeof(cursor)));
    display(SOFTWARE_CURSOR);
    write_reg(VIRTIO_Status, 0);
    assert(!capsets());
    puts("PASS software cursor with a full primary queue");
}

static void test_submit(void)
{
    struct virtio_gpu_ctx_create ctx = {
        .hdr = {.type = VIRTIO_GPU_CMD_CTX_CREATE, .ctx_id = 7}};
    OK(ctx);
    const struct {
        struct virtio_gpu_cmd_submit req;
        uint32_t nop;
    } cmd = {.req = {.hdr = {.type = VIRTIO_GPU_CMD_SUBMIT_3D,
                             .ctx_id = 7,
                             .flags = VIRTIO_GPU_FLAG_FENCE,
                             .fence_id = UINT64_C(0x1234567887654321)},
                     .size = sizeof(uint32_t)}};
    OK(cmd);
    puts("PASS deferred SUBMIT_3D fence and descriptor lifetime");
}

static void fill_frame(unsigned i)
{
    for (unsigned j = 0; j < SIDE * SIDE; j++)
        memcpy(ram + BACKING / 4 + j, cases[i].wire, 4);
}

static void test_formats(void)
{
    /* R8_UNORM is a VirGL format outside the 2D command's format list. */
    struct virtio_gpu_res_create_2d create = {
        .hdr.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_2D,
        .resource_id = 1,
        .width = SIDE,
        .height = SIDE,
        .format = 64};
    assert(submit(&create, sizeof(create)) ==
           VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER);
    const struct virtio_gpu_res_unref unref = {
        .hdr.type = VIRTIO_GPU_CMD_RESOURCE_UNREF, .resource_id = 1};
    const struct virtio_gpu_resource_create_3d tex = {
        .hdr.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_3D,
        .resource_id = 1,
        .target = 2,
        .format = 64,
        .bind = 1U << 3,
        .width = SIDE,
        .height = SIDE,
        .depth = 1,
        .array_size = 1};
    OK(tex);
    OK(unref);
    puts("PASS R8_UNORM is accepted only for CREATE_3D");

    const struct {
        struct virtio_gpu_res_attach_backing req;
        struct virtio_gpu_mem_entry entry;
    } backing = {.req = {.hdr.type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING,
                         .resource_id = 1,
                         .nr_entries = 1},
                 .entry = {.addr = BACKING, .length = FRAME_SIZE}};
    const struct virtio_gpu_trans_to_host_2d transfer = {
        .hdr.type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D,
        .resource_id = 1,
        .r = {.width = SIDE, .height = SIDE}};
    const struct virtio_gpu_set_scanout scanout = {
        .hdr.type = VIRTIO_GPU_CMD_SET_SCANOUT,
        .resource_id = 1,
        .r = {.width = SIDE, .height = SIDE}};
    const struct virtio_gpu_res_flush flush = {
        .hdr.type = VIRTIO_GPU_CMD_RESOURCE_FLUSH,
        .resource_id = 1,
        .r = {.width = SIDE, .height = SIDE}};
    struct virtio_gpu_update_cursor cursor = {
        .hdr.type = VIRTIO_GPU_CMD_UPDATE_CURSOR, .resource_id = 1};
    for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
        create.format = cases[i].format;
        fill_frame(i);
        OK(create);
        OK(backing);
        OK(transfer);
        OK(scanout);
        OK(flush);
        /* A later transfer must leave the queued frame intact. */
        memset(ram + BACKING / 4, 0, FRAME_SIZE);
        OK(transfer);
        display(PRIMARY);

        /* Only the final cursor has color. Check its pixels and position. */
        for (unsigned x = 0; x <= LAST_X; x++) {
            if (x == LAST_X) {
                fill_frame(i);
                OK(transfer);
            }
            cursor.pos.x = x;
            cursor.hdr.flags = x % 2 ? VIRTIO_GPU_FLAG_FENCE : 0;
            cursor.hdr.fence_id = UINT64_C(0x100000000) + x;
            assert(submit(&cursor, sizeof(cursor)) ==
                   (x % 2 ? VIRTIO_GPU_RESP_OK_NODATA : 0));
        }
        display(CURSOR);
        OK(unref);
    }
}

static void *client(void *arg)
{
    virtio_gpu_init(&gpu);
    assert(virtio_gpu_bind(&gpu, arg));
    virtio_gpu_register_scanout(&gpu, SIDE, SIDE);
    assert(!capsets());
    test_software_cursor();
    negotiate(true);
    test_submit();
    test_formats();
    assert(virtio_gpu_finish(&gpu));
    return NULL;
}

void __real_SDL_GL_SwapWindow(SDL_Window *window);
void __wrap_SDL_GL_SwapWindow(SDL_Window *window)
{
    /* Each format produces the primary alone, then the cursor over black. */
    unsigned pos = swaps++, i = pos / 2;
    assert(i < ARRAY_SIZE(cases));
    uint8_t rgba[4];
    glReadBuffer(GL_BACK);
    glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    assert(glGetError() == GL_NO_ERROR);
    printf("2D format %u %s RGBA = %u %u %u %u\n", cases[i].format,
           pos % 2 ? "cursor on black" : "primary", rgba[0], rgba[1], rgba[2],
           rgba[3]);
    if (pos % 2) {
        /* The driver may round blended values either way. */
        assert(rgba[0] == 97 && abs(rgba[1] - 50) <= 1 &&
               abs(rgba[2] - 30) <= 1 && rgba[3] == 255);
    } else {
        assert(rgba[0] == 255 && rgba[1] == 131 && rgba[2] == 79 &&
               rgba[3] == (cases[i].opaque ? 255 : 97));
    }
    __real_SDL_GL_SwapWindow(window);
}

static void present(struct vgpu_gl_presenter *presenter, enum frame frame)
{
    struct vgpu_display_cmd cmd;
    unsigned seen = 0;
    while (vgpu_display_pop_cmd(&cmd)) {
        if (cmd.type == VGPU_DISPLAY_CMD_PRIMARY_SET ||
            cmd.type == VGPU_DISPLAY_CMD_CURSOR_SET) {
            bool cursor = cmd.type == VGPU_DISPLAY_CMD_CURSOR_SET;
            struct vgpu_display_payload *p =
                cursor ? cmd.u.cursor_set.payload : cmd.u.primary_set.payload;
            if (frame == SOFTWARE_CURSOR) {
                assert(p->kind == VGPU_DISPLAY_CPU);
                seen += cursor;
            } else {
                assert(cursor == (frame == CURSOR) &&
                       p->kind == VGPU_DISPLAY_GPU);
                if (cursor)
                    assert(cmd.u.cursor_set.x == LAST_X);
                assert(
                    vgpu_gl_presenter_take_image(presenter, &p->image, cursor)
                        .accepted);
                SDL_Rect rect = {0, 0, SIDE, SIDE};
                assert(vgpu_gl_presenter_present(presenter, SIDE, SIDE,
                                                 cursor ? &rect : NULL));
                assert(vgpu_gl_presenter_clear(presenter, cursor).accepted);
                seen++;
            }
        }
        vgpu_display_release_cmd(&cmd);
    }
    assert(seen == 1);
}

int main(void)
{
    /* Request alpha before creating the root and presenter, including
     * any context recreated by RESET. */
    assert(!SDL_InitSubSystem(SDL_INIT_VIDEO));
    assert(!SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 8));
    struct vgpu_gl_domain *domain = vgpu_gl_domain_create();
    assert(domain);
    struct vgpu_renderer *renderer = vgpu_renderer_create(domain);
    assert(renderer);
    SDL_Window *window =
        SDL_CreateWindow("vgpu formats", 0, 0, SIDE, SIDE,
                         SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
    assert(window);
    struct vgpu_gl_presenter *presenter =
        vgpu_gl_presenter_create(domain, window);
    assert(presenter);
    pthread_t emulator;
    assert(!pthread_create(&emulator, NULL, client, renderer));
    while (!vgpu_renderer_client_done(renderer)) {
        assert(vgpu_renderer_service(renderer));
        enum frame frame = atomic_load(&requested);
        if (frame != IDLE) {
            present(presenter, frame);
            atomic_store(&requested, IDLE);
        }
        vgpu_gl_collect_retired(domain);
    }
    assert(!pthread_join(emulator, NULL));
    assert(swaps == ARRAY_SIZE(cases) * 2);
    puts("PASS all 2D layouts preserve scanout color and cursor alpha");
    vgpu_gl_presenter_destroy(presenter);
    SDL_DestroyWindow(window);
    vgpu_renderer_destroy(renderer);
    vgpu_gl_domain_destroy(domain);
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
}
