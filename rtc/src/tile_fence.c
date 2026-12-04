/* SPDX-License-Identifier: GPL-3.0-only */
/* Dual-fence tile reclamation implementation (portable C11, lock-free). */

#include "lume_tile_fence.h"

#include <errno.h>
#include <stddef.h>

int lume_tile_fence_init(LumeTileFence* f, uint32_t tile_id,
                         LumeTileFenceReleaseFn release_cb, void* release_ctx) {
    if (f == NULL) {
        return -EINVAL;
    }
    f->tile_id = tile_id;
    __atomic_store_n(&f->mask, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&f->destroyed, 0u, __ATOMIC_RELAXED);
    f->reserved = 0u;
    f->release_cb = release_cb;
    f->release_ctx = release_ctx;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    return 0;
}

uint32_t lume_tile_fence_mark_bus_evicted(LumeTileFence* f) {
    if (f == NULL) {
        return 0u;
    }
    return __atomic_or_fetch(&f->mask, LUME_TILE_FENCE_BUS_EVICTED, __ATOMIC_ACQ_REL);
}

uint32_t lume_tile_fence_mark_render_released(LumeTileFence* f) {
    if (f == NULL) {
        return 0u;
    }
    return __atomic_or_fetch(&f->mask, LUME_TILE_FENCE_RENDER_FRAMES_RELEASED, __ATOMIC_ACQ_REL);
}

uint32_t lume_tile_fence_mask(const LumeTileFence* f) {
    if (f == NULL) {
        return 0u;
    }
    return __atomic_load_n(&f->mask, __ATOMIC_ACQUIRE);
}

bool lume_tile_fence_is_ready(const LumeTileFence* f) {
    return (lume_tile_fence_mask(f) & LUME_TILE_FENCE_ALL) == LUME_TILE_FENCE_ALL;
}

bool lume_tile_fence_is_destroyed(const LumeTileFence* f) {
    if (f == NULL) {
        return false;
    }
    return __atomic_load_n(&f->destroyed, __ATOMIC_ACQUIRE) != 0u;
}

int lume_tile_fence_claim_destroy(LumeTileFence* f) {
    if (f == NULL) {
        return -EINVAL;
    }
    if (__atomic_load_n(&f->destroyed, __ATOMIC_ACQUIRE) != 0u) {
        return -EALREADY;
    }
    uint32_t cur = __atomic_load_n(&f->mask, __ATOMIC_ACQUIRE);
    if ((cur & LUME_TILE_FENCE_ALL) != LUME_TILE_FENCE_ALL) {
        return -EBUSY;
    }
    uint32_t expected = 0u;
    if (!__atomic_compare_exchange_n(&f->destroyed, &expected, 1u, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return -EALREADY;
    }
    return 0;
}

void lume_tile_fence_abort_destroy(LumeTileFence* f) {
    if (f == NULL) {
        return;
    }
    __atomic_store_n(&f->destroyed, 0u, __ATOMIC_RELEASE);
}

void lume_tile_fence_finish_destroy(LumeTileFence* f) {
    if (f != NULL && f->release_cb != NULL) {
        f->release_cb(f->release_ctx, f->tile_id);
    }
}

int lume_tile_fence_try_destroy(LumeTileFence* f) {
    int rc = lume_tile_fence_claim_destroy(f);
    if (rc != 0) {
        return rc;
    }
    lume_tile_fence_finish_destroy(f);
    return 0;
}
