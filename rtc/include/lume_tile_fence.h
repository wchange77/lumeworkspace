/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Dual-fence tile reclamation guard (Contract 1 / Wave 2.5 D2).
 *
 * A tile's native handles and decoder/pool resources may only be released once
 * BOTH fences are satisfied:
 *   1. LUME_TILE_FENCE_BUS_EVICTED            (1u << 0)
 *   2. LUME_TILE_FENCE_RENDER_FRAMES_RELEASED (1u << 1)
 *
 * Thread-safe, lock-free, C11 and C++17 header compatible.
 */

#ifndef LUME_TILE_FENCE_H
#define LUME_TILE_FENCE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__GNUC__) || defined(__clang__)
#ifndef LUME_RTC_EXPORT
#define LUME_RTC_EXPORT __attribute__((visibility("default")))
#endif
#else
#ifndef LUME_RTC_EXPORT
#define LUME_RTC_EXPORT
#endif
#endif

#define LUME_TILE_FENCE_BUS_EVICTED            (1u << 0)
#define LUME_TILE_FENCE_RENDER_FRAMES_RELEASED (1u << 1)
#define LUME_TILE_FENCE_ALL                    (LUME_TILE_FENCE_BUS_EVICTED | LUME_TILE_FENCE_RENDER_FRAMES_RELEASED)

typedef void (*LumeTileFenceReleaseFn)(void* ctx, uint32_t tile_id);

typedef struct LumeTileFence {
    uint32_t tile_id;
    uint32_t mask;      /* atomic bitmask of LUME_TILE_FENCE_* */
    uint32_t destroyed; /* atomic 0 -> 1 transition guarantees single release */
    uint32_t reserved;
    LumeTileFenceReleaseFn release_cb;
    void* release_ctx;
} LumeTileFence;

/* Initializes a dual-fence guard. release_cb may be NULL. Returns 0 or -EINVAL. */
LUME_RTC_EXPORT int lume_tile_fence_init(LumeTileFence* f, uint32_t tile_id,
                                         LumeTileFenceReleaseFn release_cb, void* release_ctx);

/* Sets LUME_TILE_FENCE_BUS_EVICTED and returns the updated fence bitmask (0 if f == NULL). */
LUME_RTC_EXPORT uint32_t lume_tile_fence_mark_bus_evicted(LumeTileFence* f);

/* Sets LUME_TILE_FENCE_RENDER_FRAMES_RELEASED and returns the updated fence bitmask. */
LUME_RTC_EXPORT uint32_t lume_tile_fence_mark_render_released(LumeTileFence* f);

/* Returns current bitmask (0 if f == NULL). */
LUME_RTC_EXPORT uint32_t lume_tile_fence_mask(const LumeTileFence* f);

/* True when both BUS_EVICTED and RENDER_FRAMES_RELEASED are set. */
LUME_RTC_EXPORT bool lume_tile_fence_is_ready(const LumeTileFence* f);

/* True once lume_tile_fence_try_destroy() has succeeded. */
LUME_RTC_EXPORT bool lume_tile_fence_is_destroyed(const LumeTileFence* f);

/*
 * Two-phase atomic reclamation helpers for callers that must tear down
 * underlying resources BEFORE invoking release_cb:
 *
 * - lume_tile_fence_claim_destroy():
 *     * Returns -EINVAL if f == NULL.
 *     * Returns -EALREADY if already claimed/destroyed (or lost a concurrent race).
 *     * Returns -EBUSY if either BUS_EVICTED or RENDER_FRAMES_RELEASED is not set.
 *     * Returns 0 ONLY for the unique caller winning the atomic 0 -> 1 transition.
 * - lume_tile_fence_abort_destroy():
 *     * Rolls back the 1 -> 0 claim if underlying teardown failed (e.g. -EBUSY),
 *       leaving release_cb uninvoked so a later retry may succeed.
 * - lume_tile_fence_finish_destroy():
 *     * Invokes release_cb(release_ctx, tile_id) once after teardown completes.
 */
LUME_RTC_EXPORT int lume_tile_fence_claim_destroy(LumeTileFence* f);
LUME_RTC_EXPORT void lume_tile_fence_abort_destroy(LumeTileFence* f);
LUME_RTC_EXPORT void lume_tile_fence_finish_destroy(LumeTileFence* f);

/*
 * Attempts to destroy/reclaim the tile behind the dual fence in one step:
 * - Returns -EINVAL if f == NULL.
 * - Returns -EBUSY if either BUS_EVICTED or RENDER_FRAMES_RELEASED is not yet set.
 * - Returns -EALREADY for any caller that loses the atomic 0 -> 1 race or calls
 *   again after destruction has already been claimed.
 * - Returns 0 ONLY for the unique caller winning destruction; invokes
 *   release_cb(release_ctx, tile_id) once before returning 0.
 */
LUME_RTC_EXPORT int lume_tile_fence_try_destroy(LumeTileFence* f);

#ifdef __cplusplus
}
#endif

#endif /* LUME_TILE_FENCE_H */
