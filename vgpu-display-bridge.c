#include <stdlib.h>

#include "vgpu-display-bridge.h"

static void release_payload(struct vgpu_display_payload *payload)
{
#if SEMU_HAS(VIRGL)
    if (payload && payload->kind == VGPU_DISPLAY_GPU)
        vgpu_image_retire(payload->image);
#endif
    free(payload);
}

/* Queued snapshots can retain much more memory than an input event.
 * Bound the primary backlog independently of cursor state. */
#define VGPU_DISPLAY_CMD_QUEUE_SIZE 64U
#define VGPU_DISPLAY_CMD_QUEUE_MASK (VGPU_DISPLAY_CMD_QUEUE_SIZE - 1U)

/* Reliable state for plane clear/removal events. The producer advances
 * 'generation' when the guest detaches a plane. The SDL consumer mirrors the
 * last applied value in 'consumed_generation'. A clear invalidates older
 * commands regardless of which path carries their payload.
 */
struct vgpu_display_plane_clear_state {
    uint32_t generation;
    uint32_t consumed_generation;
};

static struct vgpu_display_plane_clear_state
    vgpu_display_primary_clear[VIRTIO_GPU_MAX_SCANOUTS];
static struct vgpu_display_plane_clear_state
    vgpu_display_cursor_clear[VIRTIO_GPU_MAX_SCANOUTS];
static uint32_t vgpu_display_scanout_count = 1U;

/* The primary ring and cursor slots share one producer (the GPU device)
 * and one consumer (the window backend). The device validates scanout IDs
 * before publishing commands.
 */
static struct vgpu_display_cmd
    vgpu_display_cmd_queue[VGPU_DISPLAY_CMD_QUEUE_SIZE];
static uint32_t vgpu_display_cmd_head;
static uint32_t vgpu_display_cmd_tail;

static bool vgpu_display_unavailable;

/* One pending cursor state per scanout. Either side may claim the pending
 * slot, but only the producer publishes it. If the consumer got there first,
 * it may still be copying that slot. Write the other one instead. The next
 * consumer exchange releases its previous slot before claiming another. */
struct cursor_state {
    struct vgpu_display_cmd slots[2], *pending;
    unsigned last; /* producer only */
};
static struct cursor_state cursors[VIRTIO_GPU_MAX_SCANOUTS];

static bool publish_cursor(const struct vgpu_display_cmd *cmd)
{
    struct cursor_state *s = &cursors[cmd->scanout_id];
    bool move = cmd->type == VGPU_DISPLAY_CMD_CURSOR_MOVE;
    struct vgpu_display_cmd *slot =
        __atomic_exchange_n(&s->pending, NULL, __ATOMIC_ACQ_REL);
    if (slot && move && slot->generation == cmd->generation &&
        slot->type == VGPU_DISPLAY_CMD_CURSOR_SET) {
        slot->u.cursor_set.x = cmd->u.cursor_move.x;
        slot->u.cursor_set.y = cmd->u.cursor_move.y;
        slot->u.cursor_set.moved = true;
    } else {
        if (slot)
            vgpu_display_release_cmd(slot);
        else {
            s->last ^= 1;
            slot = &s->slots[s->last];
        }
        *slot = *cmd;
    }
    __atomic_store_n(&s->pending, slot, __ATOMIC_RELEASE);
    return true;
}

static bool take_cursor(struct vgpu_display_cmd *out)
{
    static unsigned next;
    unsigned count =
        __atomic_load_n(&vgpu_display_scanout_count, __ATOMIC_ACQUIRE);
    for (unsigned n = 0; n < count; n++) {
        if (next >= count)
            next = 0;
        struct cursor_state *s = &cursors[next++];
        if (!__atomic_load_n(&s->pending, __ATOMIC_ACQUIRE))
            continue;
        struct vgpu_display_cmd *slot =
            __atomic_exchange_n(&s->pending, NULL, __ATOMIC_ACQ_REL);
        if (slot) {
            *out = *slot;
            return true;
        }
    }
    return false;
}

static bool vgpu_display_is_cmd_stale(const struct vgpu_display_cmd *cmd)
{
    switch (cmd->type) {
    case VGPU_DISPLAY_CMD_PRIMARY_SET:
        return cmd->generation !=
               __atomic_load_n(
                   &vgpu_display_primary_clear[cmd->scanout_id].generation,
                   __ATOMIC_ACQUIRE);
    case VGPU_DISPLAY_CMD_CURSOR_SET:
    case VGPU_DISPLAY_CMD_CURSOR_MOVE:
        return cmd->generation !=
               __atomic_load_n(
                   &vgpu_display_cursor_clear[cmd->scanout_id].generation,
                   __ATOMIC_ACQUIRE);
    default:
        return false;
    }
}

static bool vgpu_display_pop_pending_clear_cmd(
    struct vgpu_display_plane_clear_state *states,
    enum vgpu_display_cmd_type type,
    struct vgpu_display_cmd *cmd)
{
    uint32_t scanout_count =
        __atomic_load_n(&vgpu_display_scanout_count, __ATOMIC_ACQUIRE);

    for (uint32_t i = 0; i < scanout_count; i++) {
        struct vgpu_display_plane_clear_state *state = &states[i];
        uint32_t generation =
            __atomic_load_n(&state->generation, __ATOMIC_ACQUIRE);

        if (state->consumed_generation == generation)
            continue;

        state->consumed_generation = generation;

        *cmd = (struct vgpu_display_cmd) {
            .type = type,
            .scanout_id = i,
            .generation = generation,
        };
        return true;
    }

    return false;
}

void vgpu_display_set_scanout_count(uint32_t scanout_count)
{
    if (scanout_count > VIRTIO_GPU_MAX_SCANOUTS)
        scanout_count = VIRTIO_GPU_MAX_SCANOUTS;

    __atomic_store_n(&vgpu_display_scanout_count, scanout_count,
                     __ATOMIC_RELEASE);
}

void vgpu_display_publish_primary_clear(uint32_t scanout_id)
{
    if (__atomic_load_n(&vgpu_display_unavailable, __ATOMIC_ACQUIRE))
        return;

    __atomic_add_fetch(&vgpu_display_primary_clear[scanout_id].generation, 1U,
                       __ATOMIC_ACQ_REL);
}

void vgpu_display_publish_cursor_clear(uint32_t scanout_id)
{
    if (__atomic_load_n(&vgpu_display_unavailable, __ATOMIC_ACQUIRE))
        return;

    __atomic_add_fetch(&vgpu_display_cursor_clear[scanout_id].generation, 1U,
                       __ATOMIC_ACQ_REL);
}

static bool vgpu_display_is_cmd_queue_full(void)
{
    uint32_t head = __atomic_load_n(&vgpu_display_cmd_head, __ATOMIC_RELAXED);
    uint32_t tail = __atomic_load_n(&vgpu_display_cmd_tail, __ATOMIC_ACQUIRE);
    uint32_t next = (head + 1U) & VGPU_DISPLAY_CMD_QUEUE_MASK;
    return next == tail;
}

static bool vgpu_display_push_cmd(struct vgpu_display_cmd *cmd)
{
    uint32_t head = __atomic_load_n(&vgpu_display_cmd_head, __ATOMIC_RELAXED);
    uint32_t tail = __atomic_load_n(&vgpu_display_cmd_tail, __ATOMIC_ACQUIRE);
    uint32_t next = (head + 1U) & VGPU_DISPLAY_CMD_QUEUE_MASK;

    /* Keep the producer non-blocking. If the window backend falls behind,
     * prefer dropping lossy display updates over stalling guest/device
     * execution on the emulator thread. Clear commands do not use this queue.
     */
    if (next == tail) {
        vgpu_display_release_cmd(cmd);
        return false;
    }

    vgpu_display_cmd_queue[head] = *cmd;
    __atomic_store_n(&vgpu_display_cmd_head, next, __ATOMIC_RELEASE);
    return true;
}

static bool vgpu_display_pop_queued_cmd(struct vgpu_display_cmd *cmd,
                                        uint32_t head)
{
    uint32_t tail = __atomic_load_n(&vgpu_display_cmd_tail, __ATOMIC_RELAXED);

    if (tail == head)
        return false;

    *cmd = vgpu_display_cmd_queue[tail];
    __atomic_store_n(&vgpu_display_cmd_tail,
                     (tail + 1U) & VGPU_DISPLAY_CMD_QUEUE_MASK,
                     __ATOMIC_RELEASE);
    return true;
}

void vgpu_display_release_cmd(struct vgpu_display_cmd *cmd)
{
    switch (cmd->type) {
    case VGPU_DISPLAY_CMD_PRIMARY_SET:
        release_payload(cmd->u.primary_set.payload);
        break;
    case VGPU_DISPLAY_CMD_CURSOR_SET:
        release_payload(cmd->u.cursor_set.payload);
        break;
    default:
        break;
    }
}

bool vgpu_display_pop_cmd(struct vgpu_display_cmd *cmd)
{
    /* Return true when '*cmd' is filled with a clear command or a valid queued
     * frame/move command. Stale queued commands are released and skipped;
     * return false only when no command remains.
     */
    for (;;) {
        /* Acquire the producer's head before checking clear generations.
         * Otherwise a concurrent clear followed by a set can appear as a
         * valid set first, then a clear that erases the new frame. */
        uint32_t head =
            __atomic_load_n(&vgpu_display_cmd_head, __ATOMIC_ACQUIRE);
        /* Acquire before reading clear generations, just like the ring.
         * Keep the claim across any intervening clears. Alternate with a
         * nonempty primary ring to avoid starvation in either direction. */
        static struct vgpu_display_cmd cursor;
        static bool claimed, primary_turn;
        if (!claimed &&
            (!primary_turn ||
             head == __atomic_load_n(&vgpu_display_cmd_tail, __ATOMIC_RELAXED)))
            claimed = take_cursor(&cursor);
        if (vgpu_display_pop_pending_clear_cmd(vgpu_display_primary_clear,
                                               VGPU_DISPLAY_CMD_PRIMARY_CLEAR,
                                               cmd))
            return true;
        if (vgpu_display_pop_pending_clear_cmd(
                vgpu_display_cursor_clear, VGPU_DISPLAY_CMD_CURSOR_CLEAR, cmd))
            return true;

        primary_turn = claimed;
        if (claimed) {
            claimed = false;
            *cmd = cursor;
            if (!vgpu_display_is_cmd_stale(cmd))
                return true;
            vgpu_display_release_cmd(cmd);
            continue;
        }
        /* Pop the command and check if it is still valid. */
        if (!vgpu_display_pop_queued_cmd(cmd, head))
            return false;
        if (!vgpu_display_is_cmd_stale(cmd))
            return true;

        /* Drop invalid command and continue. */
        vgpu_display_release_cmd(cmd);
    }
}

void vgpu_display_set_unavailable(void)
{
    struct vgpu_display_cmd cmd;

    /* This is an init-only fallback path for frontend initialization
     * failure, before the emulator thread starts publishing display commands.
     * It is not a concurrent shutdown primitive: a producer could otherwise
     * observe 'vgpu_display_unavailable == false', race with this drain, and
     * enqueue a payload after the queue was already drained.
     *
     * Still publish the latch atomically so later call sites keep the same
     * one-way handoff rule.
     */
    __atomic_store_n(&vgpu_display_unavailable, true, __ATOMIC_RELEASE);

    while (vgpu_display_pop_cmd(&cmd))
        vgpu_display_release_cmd(&cmd);
}

bool vgpu_display_is_available(void)
{
    return !__atomic_load_n(&vgpu_display_unavailable, __ATOMIC_ACQUIRE);
}

bool vgpu_display_can_publish_primary(void)
{
    return vgpu_display_is_available() && !vgpu_display_is_cmd_queue_full();
}

bool vgpu_display_publish_primary_set(uint32_t scanout_id,
                                      struct vgpu_display_payload *payload)
{
    if (__atomic_load_n(&vgpu_display_unavailable, __ATOMIC_ACQUIRE)) {
        release_payload(payload);
        return false;
    }

    struct vgpu_display_cmd cmd = {
        .type = VGPU_DISPLAY_CMD_PRIMARY_SET,
        .scanout_id = scanout_id,
        .generation =
            __atomic_load_n(&vgpu_display_primary_clear[scanout_id].generation,
                            __ATOMIC_ACQUIRE),
        .u.primary_set = {.payload = payload},
    };
    return vgpu_display_push_cmd(&cmd);
}

bool vgpu_display_publish_cursor_set(uint32_t scanout_id,
                                     struct vgpu_display_payload *payload,
                                     int32_t x,
                                     int32_t y,
                                     uint32_t hot_x,
                                     uint32_t hot_y)
{
    if (__atomic_load_n(&vgpu_display_unavailable, __ATOMIC_ACQUIRE)) {
        release_payload(payload);
        return false;
    }

    struct vgpu_display_cmd cmd = {
        .type = VGPU_DISPLAY_CMD_CURSOR_SET,
        .scanout_id = scanout_id,
        .generation =
            __atomic_load_n(&vgpu_display_cursor_clear[scanout_id].generation,
                            __ATOMIC_ACQUIRE),
        .u.cursor_set =
            {
                .payload = payload,
                .x = x,
                .y = y,
                .hot_x = hot_x,
                .hot_y = hot_y,
            },
    };
    return publish_cursor(&cmd);
}

bool vgpu_display_publish_cursor_move(uint32_t scanout_id, int32_t x, int32_t y)
{
    if (__atomic_load_n(&vgpu_display_unavailable, __ATOMIC_ACQUIRE))
        return false;

    struct vgpu_display_cmd cmd = {
        .type = VGPU_DISPLAY_CMD_CURSOR_MOVE,
        .scanout_id = scanout_id,
        .generation =
            __atomic_load_n(&vgpu_display_cursor_clear[scanout_id].generation,
                            __ATOMIC_ACQUIRE),
        .u.cursor_move = {.x = x, .y = y},
    };
    return publish_cursor(&cmd);
}
