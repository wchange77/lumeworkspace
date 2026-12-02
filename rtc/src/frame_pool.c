/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Bounded per-tile FrameIngress ring-pool (<= 3 in-flight frames).
 * Zero third-party dependencies: standard C11 (<stdatomic.h>) + POSIX pthreads.
 */

#include "lume_frame_ingress.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

typedef enum LumeSlotState {
    LUME_SLOT_FREE = 0,
    LUME_SLOT_ACQUIRED = 1,
    LUME_SLOT_PENDING = 2,
    LUME_SLOT_CONSUMED = 3
} LumeSlotState;

typedef struct LumeReleasePending {
    void (*cb)(void* ctx, uint64_t frame_seq);
    void* ctx;
    uint64_t frame_seq;
    bool active;
} LumeReleasePending;

typedef struct LumePoolSlot {
    LumeSlotState state;
    uint32_t gen;
    uint64_t acquired_epoch;
    LumeFrameDescriptor desc;
} LumePoolSlot;

struct LumeFramePool {
    pthread_mutex_t mu;
    _Atomic bool paused_flag;
    uint32_t tile_id;
    uint32_t capacity;
    int32_t pending_idx;
    uint32_t acquired_count;
    uint32_t consumed_count;
    uint64_t epoch;
    uint64_t submitted_total;
    uint64_t consumed_total;
    uint64_t released_total;
    uint64_t superseded_total;
    uint64_t drained_total;
    uint64_t dropped_full_total;
    uint64_t dropped_paused_total;
    LumePoolSlot slots[LUME_FRAME_POOL_MAX_IN_FLIGHT];
};

static inline void bump_gen(uint32_t* gen) {
    uint32_t next = *gen + 1u;
    if (next == 0u) {
        next = 1u;
    }
    *gen = next;
}

static inline LumeFrameToken make_token(uint32_t gen, uint32_t idx) {
    return ((uint64_t)gen << 32) | (uint64_t)(idx + 1u);
}

static inline bool decode_token(LumeFrameToken token,
                                uint32_t capacity,
                                uint32_t* out_gen,
                                uint32_t* out_idx) {
    if (token == LUME_FRAME_TOKEN_INVALID) {
        return false;
    }
    uint32_t raw_idx = (uint32_t)(token & 0xFFFFFFFFu);
    uint32_t gen = (uint32_t)(token >> 32);
    if (raw_idx == 0u || gen == 0u) {
        return false;
    }
    uint32_t idx = raw_idx - 1u;
    if (idx >= capacity) {
        return false;
    }
    *out_gen = gen;
    *out_idx = idx;
    return true;
}

static inline LumeReleasePending capture_release(const LumeFrameDescriptor* desc) {
    LumeReleasePending r;
    r.cb = desc->release_cb;
    r.ctx = desc->release_ctx;
    r.frame_seq = desc->frame_seq;
    r.active = (desc->release_cb != NULL);
    return r;
}

static inline void invoke_release(const LumeReleasePending* r) {
    if (r->active && r->cb != NULL) {
        r->cb(r->ctx, r->frame_seq);
    }
}

static bool validate_descriptor(uint32_t expected_tile_id,
                                const LumeFrameDescriptor* desc) {
    if (desc == NULL) {
        return false;
    }
    if (desc->tile_id != expected_tile_id) {
        return false;
    }
    if (desc->width == 0u || desc->height == 0u) {
        return false;
    }

    switch (desc->format) {
        case LUME_FMT_NV12:
        case LUME_FMT_P010:
            if (desc->stride[0] == 0u || desc->stride[1] == 0u) {
                return false;
            }
            break;
        case LUME_FMT_BGRA8:
        case LUME_FMT_RGBA8:
            if (desc->stride[0] == 0u) {
                return false;
            }
            break;
        default:
            return false;
    }

    switch (desc->handle_kind) {
        case LUME_HANDLE_DMABUF_FD:
            if (desc->native_handle < 0) {
                return false;
            }
            break;
        case LUME_HANDLE_AHARDWAREBUFFER:
            if (desc->native_handle == 0) {
                return false;
            }
            break;
        case LUME_HANDLE_DXGI_SHARED:
        case LUME_HANDLE_IOSURFACE:
        case LUME_HANDLE_CPU_SHM:
            break;
        default:
            return false;
    }

    return true;
}

LumePoolStatus lume_frame_pool_create(uint32_t tile_id,
                                      uint32_t capacity,
                                      LumeFramePool** out_pool) {
    if (out_pool == NULL) {
        return LUME_POOL_ERR_INVALID_ARG;
    }
    *out_pool = NULL;

    if (capacity == 0u || capacity > LUME_FRAME_POOL_MAX_IN_FLIGHT) {
        return LUME_POOL_ERR_INVALID_ARG;
    }

    LumeFramePool* pool = (LumeFramePool*)calloc(1u, sizeof(*pool));
    if (pool == NULL) {
        return LUME_POOL_ERR_OOM;
    }

    if (pthread_mutex_init(&pool->mu, NULL) != 0) {
        free(pool);
        return LUME_POOL_ERR_OOM;
    }

    atomic_init(&pool->paused_flag, false);
    pool->tile_id = tile_id;
    pool->capacity = capacity;
    pool->pending_idx = -1;
    pool->epoch = 1u;

    for (uint32_t i = 0u; i < capacity; ++i) {
        pool->slots[i].state = LUME_SLOT_FREE;
        pool->slots[i].gen = 1u;
    }

    *out_pool = pool;
    return LUME_POOL_OK;
}

void lume_frame_pool_destroy(LumeFramePool* pool) {
    if (pool == NULL) {
        return;
    }

    LumeReleasePending pending_releases[LUME_FRAME_POOL_MAX_IN_FLIGHT];
    size_t release_count = 0u;

    pthread_mutex_lock(&pool->mu);
    for (uint32_t i = 0u; i < pool->capacity; ++i) {
        LumePoolSlot* slot = &pool->slots[i];
        if (slot->state == LUME_SLOT_PENDING || slot->state == LUME_SLOT_CONSUMED) {
            pending_releases[release_count++] = capture_release(&slot->desc);
            pool->drained_total++;
            pool->released_total++;
        }
        slot->state = LUME_SLOT_FREE;
        bump_gen(&slot->gen);
    }
    pool->pending_idx = -1;
    pool->acquired_count = 0u;
    pool->consumed_count = 0u;
    pthread_mutex_unlock(&pool->mu);

    for (size_t i = 0u; i < release_count; ++i) {
        invoke_release(&pending_releases[i]);
    }

    pthread_mutex_destroy(&pool->mu);
    free(pool);
}

LumePoolStatus lume_frame_pool_acquire(LumeFramePool* pool,
                                       LumeFrameToken* out_slot_token) {
    if (pool == NULL || out_slot_token == NULL) {
        return LUME_POOL_ERR_INVALID_ARG;
    }
    *out_slot_token = LUME_FRAME_TOKEN_INVALID;

    LumeReleasePending superseded;
    memset(&superseded, 0, sizeof(superseded));

    pthread_mutex_lock(&pool->mu);

    if (atomic_load_explicit(&pool->paused_flag, memory_order_relaxed)) {
        pool->dropped_paused_total++;
        pthread_mutex_unlock(&pool->mu);
        return LUME_POOL_ERR_PAUSED;
    }

    int32_t target = -1;
    for (uint32_t i = 0u; i < pool->capacity; ++i) {
        if (pool->slots[i].state == LUME_SLOT_FREE) {
            target = (int32_t)i;
            break;
        }
    }

    if (target < 0 && pool->pending_idx >= 0) {
        target = pool->pending_idx;
        superseded = capture_release(&pool->slots[target].desc);
        pool->pending_idx = -1;
        pool->superseded_total++;
        pool->released_total++;
    }

    if (target < 0) {
        pool->dropped_full_total++;
        pthread_mutex_unlock(&pool->mu);
        return LUME_POOL_ERR_FULL;
    }

    LumePoolSlot* slot = &pool->slots[target];
    bump_gen(&slot->gen);
    slot->state = LUME_SLOT_ACQUIRED;
    slot->acquired_epoch = pool->epoch;
    pool->acquired_count++;
    *out_slot_token = make_token(slot->gen, (uint32_t)target);

    pthread_mutex_unlock(&pool->mu);

    invoke_release(&superseded);
    return LUME_POOL_OK;
}

LumePoolStatus lume_frame_pool_cancel_acquire(LumeFramePool* pool,
                                              LumeFrameToken slot_token) {
    if (pool == NULL) {
        return LUME_POOL_ERR_INVALID_ARG;
    }

    pthread_mutex_lock(&pool->mu);

    uint32_t gen = 0u;
    uint32_t idx = 0u;
    if (!decode_token(slot_token, pool->capacity, &gen, &idx)) {
        pthread_mutex_unlock(&pool->mu);
        return LUME_POOL_ERR_INVALID_TOKEN;
    }

    LumePoolSlot* slot = &pool->slots[idx];
    if (slot->state != LUME_SLOT_ACQUIRED || slot->gen != gen) {
        pthread_mutex_unlock(&pool->mu);
        return LUME_POOL_ERR_INVALID_TOKEN;
    }

    slot->state = LUME_SLOT_FREE;
    bump_gen(&slot->gen);
    pool->acquired_count--;

    pthread_mutex_unlock(&pool->mu);
    return LUME_POOL_OK;
}

LumePoolStatus lume_frame_pool_submit(LumeFramePool* pool,
                                      LumeFrameToken slot_token,
                                      const LumeFrameDescriptor* desc) {
    if (pool == NULL || !validate_descriptor(pool->tile_id, desc)) {
        return LUME_POOL_ERR_INVALID_ARG;
    }

    LumeReleasePending superseded;
    memset(&superseded, 0, sizeof(superseded));

    pthread_mutex_lock(&pool->mu);

    uint32_t gen = 0u;
    uint32_t idx = 0u;
    if (!decode_token(slot_token, pool->capacity, &gen, &idx)) {
        pthread_mutex_unlock(&pool->mu);
        return LUME_POOL_ERR_INVALID_TOKEN;
    }

    LumePoolSlot* slot = &pool->slots[idx];
    if (slot->state != LUME_SLOT_ACQUIRED || slot->gen != gen) {
        pthread_mutex_unlock(&pool->mu);
        return LUME_POOL_ERR_INVALID_TOKEN;
    }

    bool paused = atomic_load_explicit(&pool->paused_flag, memory_order_relaxed);
    if (paused || slot->acquired_epoch != pool->epoch) {
        slot->state = LUME_SLOT_FREE;
        bump_gen(&slot->gen);
        pool->acquired_count--;
        pool->dropped_paused_total++;
        pthread_mutex_unlock(&pool->mu);
        return paused ? LUME_POOL_ERR_PAUSED : LUME_POOL_ERR_STALE_EPOCH;
    }

    if (pool->pending_idx >= 0) {
        LumePoolSlot* old_slot = &pool->slots[pool->pending_idx];
        superseded = capture_release(&old_slot->desc);
        old_slot->state = LUME_SLOT_FREE;
        bump_gen(&old_slot->gen);
        pool->pending_idx = -1;
        pool->superseded_total++;
        pool->released_total++;
    }

    slot->desc = *desc;
    slot->state = LUME_SLOT_PENDING;
    bump_gen(&slot->gen);
    pool->acquired_count--;
    pool->pending_idx = (int32_t)idx;
    pool->submitted_total++;

    pthread_mutex_unlock(&pool->mu);

    invoke_release(&superseded);
    return LUME_POOL_OK;
}

LumePoolStatus lume_frame_pool_submit_direct(LumeFramePool* pool,
                                             const LumeFrameDescriptor* desc) {
    if (pool == NULL || !validate_descriptor(pool->tile_id, desc)) {
        return LUME_POOL_ERR_INVALID_ARG;
    }

    LumeReleasePending superseded;
    memset(&superseded, 0, sizeof(superseded));

    pthread_mutex_lock(&pool->mu);

    if (atomic_load_explicit(&pool->paused_flag, memory_order_relaxed)) {
        pool->dropped_paused_total++;
        pthread_mutex_unlock(&pool->mu);
        return LUME_POOL_ERR_PAUSED;
    }

    int32_t target = -1;
    for (uint32_t i = 0u; i < pool->capacity; ++i) {
        if (pool->slots[i].state == LUME_SLOT_FREE) {
            target = (int32_t)i;
            break;
        }
    }
    if (target < 0 && pool->pending_idx >= 0) {
        target = pool->pending_idx;
    }
    if (target < 0) {
        pool->dropped_full_total++;
        pthread_mutex_unlock(&pool->mu);
        return LUME_POOL_ERR_FULL;
    }

    if (pool->pending_idx >= 0) {
        int32_t old_idx = pool->pending_idx;
        superseded = capture_release(&pool->slots[old_idx].desc);
        if (old_idx != target) {
            pool->slots[old_idx].state = LUME_SLOT_FREE;
            bump_gen(&pool->slots[old_idx].gen);
        }
        pool->pending_idx = -1;
        pool->superseded_total++;
        pool->released_total++;
    }

    LumePoolSlot* slot = &pool->slots[target];
    slot->desc = *desc;
    slot->state = LUME_SLOT_PENDING;
    bump_gen(&slot->gen);
    pool->pending_idx = target;
    pool->submitted_total++;

    pthread_mutex_unlock(&pool->mu);

    invoke_release(&superseded);
    return LUME_POOL_OK;
}

LumePoolStatus lume_frame_pool_consume_latest(LumeFramePool* pool,
                                              LumeFrameDescriptor* out_desc,
                                              LumeFrameToken* out_token) {
    if (pool == NULL || out_desc == NULL || out_token == NULL) {
        return LUME_POOL_ERR_INVALID_ARG;
    }
    *out_token = LUME_FRAME_TOKEN_INVALID;

    pthread_mutex_lock(&pool->mu);

    if (pool->pending_idx < 0) {
        pthread_mutex_unlock(&pool->mu);
        return LUME_POOL_EMPTY;
    }

    uint32_t idx = (uint32_t)pool->pending_idx;
    LumePoolSlot* slot = &pool->slots[idx];
    pool->pending_idx = -1;
    bump_gen(&slot->gen);
    slot->state = LUME_SLOT_CONSUMED;
    pool->consumed_count++;
    pool->consumed_total++;

    *out_desc = slot->desc;
    *out_token = make_token(slot->gen, idx);

    pthread_mutex_unlock(&pool->mu);
    return LUME_POOL_OK;
}

LumePoolStatus lume_frame_pool_release(LumeFramePool* pool,
                                       LumeFrameToken consume_token) {
    if (pool == NULL) {
        return LUME_POOL_ERR_INVALID_ARG;
    }

    LumeReleasePending to_release;
    memset(&to_release, 0, sizeof(to_release));

    pthread_mutex_lock(&pool->mu);

    uint32_t gen = 0u;
    uint32_t idx = 0u;
    if (!decode_token(consume_token, pool->capacity, &gen, &idx)) {
        pthread_mutex_unlock(&pool->mu);
        return LUME_POOL_ERR_INVALID_TOKEN;
    }

    LumePoolSlot* slot = &pool->slots[idx];
    if (slot->state != LUME_SLOT_CONSUMED || slot->gen != gen) {
        pthread_mutex_unlock(&pool->mu);
        return LUME_POOL_ERR_INVALID_TOKEN;
    }

    to_release = capture_release(&slot->desc);
    slot->state = LUME_SLOT_FREE;
    bump_gen(&slot->gen);
    pool->consumed_count--;
    pool->released_total++;

    pthread_mutex_unlock(&pool->mu);

    invoke_release(&to_release);
    return LUME_POOL_OK;
}

LumePoolStatus lume_frame_pool_pause(LumeFramePool* pool,
                                     uint32_t* out_still_consumed) {
    if (pool == NULL) {
        return LUME_POOL_ERR_INVALID_ARG;
    }

    LumeReleasePending drained;
    memset(&drained, 0, sizeof(drained));

    pthread_mutex_lock(&pool->mu);

    atomic_store_explicit(&pool->paused_flag, true, memory_order_release);
    pool->epoch++;

    if (pool->pending_idx >= 0) {
        LumePoolSlot* slot = &pool->slots[pool->pending_idx];
        drained = capture_release(&slot->desc);
        slot->state = LUME_SLOT_FREE;
        bump_gen(&slot->gen);
        pool->pending_idx = -1;
        pool->drained_total++;
        pool->released_total++;
    }

    if (out_still_consumed != NULL) {
        *out_still_consumed = pool->consumed_count;
    }

    pthread_mutex_unlock(&pool->mu);

    invoke_release(&drained);
    return LUME_POOL_OK;
}

LumePoolStatus lume_frame_pool_resume(LumeFramePool* pool) {
    if (pool == NULL) {
        return LUME_POOL_ERR_INVALID_ARG;
    }

    pthread_mutex_lock(&pool->mu);
    atomic_store_explicit(&pool->paused_flag, false, memory_order_release);
    pool->epoch++;
    pthread_mutex_unlock(&pool->mu);

    return LUME_POOL_OK;
}

LumePoolStatus lume_frame_pool_drain(LumeFramePool* pool,
                                     uint32_t* out_still_consumed) {
    if (pool == NULL) {
        return LUME_POOL_ERR_INVALID_ARG;
    }

    LumeReleasePending drained;
    memset(&drained, 0, sizeof(drained));

    pthread_mutex_lock(&pool->mu);

    pool->epoch++;
    if (pool->pending_idx >= 0) {
        LumePoolSlot* slot = &pool->slots[pool->pending_idx];
        drained = capture_release(&slot->desc);
        slot->state = LUME_SLOT_FREE;
        bump_gen(&slot->gen);
        pool->pending_idx = -1;
        pool->drained_total++;
        pool->released_total++;
    }

    if (out_still_consumed != NULL) {
        *out_still_consumed = pool->consumed_count;
    }

    pthread_mutex_unlock(&pool->mu);

    invoke_release(&drained);
    return LUME_POOL_OK;
}

bool lume_frame_pool_is_paused(const LumeFramePool* pool) {
    if (pool == NULL) {
        return false;
    }
    return atomic_load_explicit(&pool->paused_flag, memory_order_acquire);
}

LumePoolStatus lume_frame_pool_get_stats(LumeFramePool* pool,
                                         LumeFramePoolStats* out_stats) {
    if (pool == NULL || out_stats == NULL) {
        return LUME_POOL_ERR_INVALID_ARG;
    }

    pthread_mutex_lock(&pool->mu);

    uint32_t pending = (pool->pending_idx >= 0) ? 1u : 0u;
    out_stats->tile_id = pool->tile_id;
    out_stats->capacity = pool->capacity;
    out_stats->acquired = pool->acquired_count;
    out_stats->pending = pending;
    out_stats->consumed = pool->consumed_count;
    out_stats->in_flight = pool->acquired_count + pending + pool->consumed_count;
    out_stats->paused = atomic_load_explicit(&pool->paused_flag, memory_order_relaxed);
    out_stats->epoch = pool->epoch;
    out_stats->submitted_total = pool->submitted_total;
    out_stats->consumed_total = pool->consumed_total;
    out_stats->released_total = pool->released_total;
    out_stats->superseded_total = pool->superseded_total;
    out_stats->drained_total = pool->drained_total;
    out_stats->dropped_full_total = pool->dropped_full_total;
    out_stats->dropped_paused_total = pool->dropped_paused_total;

    pthread_mutex_unlock(&pool->mu);
    return LUME_POOL_OK;
}
