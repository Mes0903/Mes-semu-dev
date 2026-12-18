#pragma once

#if !SEMU_HAS(VIRTIOGPU)
#error Only valid when Virtio-GPU is enabled.
#endif

#include <stdbool.h>
#include <stdint.h>

#include "vgpu-frame.h"

/* Immutable CPU-frame payload published by the VirtIO GPU backend and later
 * consumed by the window backend when it uploads pixels into its own textures.
 */
struct vgpu_display_cpu_payload {
    enum virtio_gpu_formats format;
    uint32_t width, height;
    uint32_t stride;
    uint32_t bits_per_pixel;
    uint8_t *pixels;
};

/* Owning payload object passed through the display queue. The bridge queues
 * and disposes this object, while GPU and window backends only fill or
 * consume the payload it carries.
 */
struct vgpu_display_payload {
#if SEMU_HAS(VIRGL)
    enum { VGPU_DISPLAY_CPU, VGPU_DISPLAY_GPU } kind;
    uint32_t width, height;
    union {
        struct vgpu_gpu_image *image;
#endif
        struct vgpu_display_cpu_payload cpu;
#if SEMU_HAS(VIRGL)
    };
#endif
};

static inline uint32_t vgpu_display_payload_width(
    const struct vgpu_display_payload *payload)
{
#if SEMU_HAS(VIRGL)
    if (payload->kind == VGPU_DISPLAY_GPU)
        return payload->width;
#endif
    return payload->cpu.width;
}

static inline uint32_t vgpu_display_payload_height(
    const struct vgpu_display_payload *payload)
{
#if SEMU_HAS(VIRGL)
    if (payload->kind == VGPU_DISPLAY_GPU)
        return payload->height;
#endif
    return payload->cpu.height;
}

/* Runtime display commands published by the GPU backend and consumed by the
 * window backend. 'PRIMARY_*' updates the main scanout image, while 'CURSOR_*'
 * updates or moves the separate cursor plane.
 *
 * Clears are reliable generation changes. Each scanout has a pending
 * cursor independent of the bounded primary ring. A move can update
 * a pending image's position without replacing the image.
 */
enum vgpu_display_cmd_type {
    VGPU_DISPLAY_CMD_PRIMARY_SET = 0,
    VGPU_DISPLAY_CMD_PRIMARY_CLEAR,
    VGPU_DISPLAY_CMD_CURSOR_SET,
    VGPU_DISPLAY_CMD_CURSOR_CLEAR,
    VGPU_DISPLAY_CMD_CURSOR_MOVE,
};

/* One synthesized display bridge command. 'scanout_id' selects which scanout
 * to update, and the union carries the payload or coordinates required by the
 * specific command type above. Both cursor commands carry the signed
 * top-left plane origin. The hotspot is the pointer offset within the
 * image. KMS clients account for it when positioning the plane.
 */
struct vgpu_display_cmd {
    enum vgpu_display_cmd_type type;
    uint32_t scanout_id;
    uint32_t generation;
    union {
        struct {
            struct vgpu_display_payload *payload;
        } primary_set;
        struct {
            struct vgpu_display_payload *payload;
            int32_t x;
            int32_t y;
            uint32_t hot_x;
            uint32_t hot_y;
            bool moved; /* A later MOVE applies even if the image fails. */
        } cursor_set;
        struct {
            int32_t x;
            int32_t y;
        } cursor_move;
    } u;
};

void vgpu_display_set_scanout_count(uint32_t scanout_count);
void vgpu_display_publish_primary_clear(uint32_t scanout_id);
void vgpu_display_publish_cursor_clear(uint32_t scanout_id);

void vgpu_display_release_cmd(struct vgpu_display_cmd *cmd);
bool vgpu_display_pop_cmd(struct vgpu_display_cmd *cmd);
void vgpu_display_set_unavailable(void);
/* A full primary ring can still accept an independent cursor. */
bool vgpu_display_is_available(void);
bool vgpu_display_can_publish_primary(void);

/* Both set calls consume the payload, even on a drop (false). */
bool vgpu_display_publish_primary_set(uint32_t scanout_id,
                                      struct vgpu_display_payload *payload);
bool vgpu_display_publish_cursor_set(uint32_t scanout_id,
                                     struct vgpu_display_payload *payload,
                                     int32_t x,
                                     int32_t y,
                                     uint32_t hot_x,
                                     uint32_t hot_y);
bool vgpu_display_publish_cursor_move(uint32_t scanout_id,
                                      int32_t x,
                                      int32_t y);
