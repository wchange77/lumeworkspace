/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * LumeWorkspace FrameIngress C ABI (Contract 1, v0.3 / ABI v2) and Bounded
 * Per-Tile Frame Ring-Pool API.
 *
 * Strictly matches docs/CONTRACTS.md Contract 1. Compatible with C11 and C++17.
 */

#ifndef LUME_FRAME_INGRESS_H
#define LUME_FRAME_INGRESS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_FRAME_INGRESS_ABI_VERSION 2u
#define LUME_FRAME_POOL_MAX_IN_FLIGHT  3u

/* ============================================================================
 * Contract 1 — FrameIngress C ABI (v0.3 / ABI v2, FROZEN)
 * ============================================================================ */

typedef enum LumePixelFormat {
    LUME_FMT_NV12 = 1,
    LUME_FMT_P010 = 2,
    LUME_FMT_BGRA8 = 3,
    LUME_FMT_RGBA8 = 4
} LumePixelFormat;

typedef enum LumeHandleKind {
    LUME_HANDLE_DMABUF_FD = 1,       /* Linux ARM64 (RKMPP -> Vulkan external memory) */
    LUME_HANDLE_DXGI_SHARED = 2,     /* Windows (WGC / D3D11 -> Vulkan win32 memory) */
    LUME_HANDLE_IOSURFACE = 3,       /* macOS (ScreenCaptureKit / VideoToolbox -> Metal/MoltenVK) */
    LUME_HANDLE_CPU_SHM = 4,         /* Fallback / test harness only */
    LUME_HANDLE_AHARDWAREBUFFER = 5  /* Android ARM64 (MediaCodec / AHardwareBuffer -> Vulkan external memory) */
} LumeHandleKind;

typedef struct LumeFrameDescriptor {
    uint32_t tile_id;
    uint64_t frame_seq;
    uint64_t capture_ts_us;      /* Monotonic timestamp (source or ingress clock) */
    uint64_t decode_done_ts_us;  /* Monotonic timestamp when ready for scanout */
    uint32_t width;
    uint32_t height;
    uint32_t stride[2];
    uint32_t offset[2];
    uint64_t modifier;           /* DRM format modifier (0 if linear) */
    LumePixelFormat format;
    LumeHandleKind handle_kind;
    int64_t native_handle;       /* fd / HANDLE / IOSurfaceID */
    void (*release_cb)(void* ctx, uint64_t frame_seq);
    void* release_ctx;
    uint64_t media_pts_us;       /* CLOCK_MONOTONIC media PTS in microseconds (0 = untimed; never overloaded with frame_seq) */
} LumeFrameDescriptor;

/* ============================================================================
 * Bounded Per-Tile Frame Ring-Pool API (<= 3 in-flight frames)
 * ============================================================================ */

typedef struct LumeFramePool LumeFramePool;

/* Opaque generational token identifying either an acquired or consumed slot. */
typedef uint64_t LumeFrameToken;
#define LUME_FRAME_TOKEN_INVALID ((LumeFrameToken)0u)

typedef enum LumePoolStatus {
    LUME_POOL_OK = 0,
    LUME_POOL_EMPTY = 1,               /* No pending frame available for consume */
    LUME_POOL_ERR_INVALID_ARG = -1,    /* NULL pointer, invalid capacity, or bad descriptor */
    LUME_POOL_ERR_OOM = -2,            /* Allocation or mutex init failure */
    LUME_POOL_ERR_FULL = -3,           /* All slots (<=3) are occupied by consumed/acquired */
    LUME_POOL_ERR_PAUSED = -4,         /* Tile is paused (hidden); submission rejected */
    LUME_POOL_ERR_INVALID_TOKEN = -5,  /* Invalid, stale, or double-released token */
    LUME_POOL_ERR_STALE_EPOCH = -6     /* Acquired before a pause/drain/resume boundary */
} LumePoolStatus;

typedef struct LumeFramePoolStats {
    uint32_t tile_id;
    uint32_t capacity;             /* Configured bound in [1, LUME_FRAME_POOL_MAX_IN_FLIGHT] */
    uint32_t in_flight;            /* acquired + pending + consumed (strictly <= capacity) */
    uint32_t acquired;             /* Producer-reserved slots awaiting submit or cancel */
    uint32_t pending;              /* Latest unconsumed frame waiting for renderer (0 or 1) */
    uint32_t consumed;             /* Frames currently checked out for GPU scanout */
    bool paused;                   /* True while tile visibility == hidden */
    uint64_t epoch;                /* Monotonic generation incremented on pause/drain/resume */
    uint64_t submitted_total;      /* Total frames accepted by the pool */
    uint64_t consumed_total;       /* Total frames checked out by renderer */
    uint64_t released_total;       /* Total frames retired (superseded + drained + released) */
    uint64_t superseded_total;     /* Unconsumed pending frames replaced by newer frames */
    uint64_t drained_total;        /* Frames retired by pause, drain, or destroy */
    uint64_t dropped_full_total;   /* Acquire/submit attempts rejected because pool was full */
    uint64_t dropped_paused_total; /* Acquire/submit attempts rejected due to pause/stale epoch */
} LumeFramePoolStats;

/*
 * Creates a bounded per-tile frame pool.
 * - capacity must be in [1, LUME_FRAME_POOL_MAX_IN_FLIGHT] (3).
 * - Zero heap allocations occur on the hot path after creation.
 */
LumePoolStatus lume_frame_pool_create(uint32_t tile_id,
                                      uint32_t capacity,
                                      LumeFramePool** out_pool);

/*
 * Destroys the pool and retires any remaining pending or consumed frames,
 * invoking their release_cb outside the internal lock so zero handles leak.
 * Passing NULL is a safe no-op.
 */
void lume_frame_pool_destroy(LumeFramePool* pool);

/*
 * Non-blocking producer slot reservation.
 * - Prefers a FREE slot; if none is free and a PENDING unconsumed frame exists,
 *   supersedes that PENDING frame (invoking its release_cb outside the lock)
 *   to keep the decode thread non-blocking.
 * - Returns LUME_POOL_ERR_FULL if all capacity slots are CONSUMED or ACQUIRED.
 * - Returns LUME_POOL_ERR_PAUSED if the tile is currently paused (hidden).
 */
LumePoolStatus lume_frame_pool_acquire(LumeFramePool* pool,
                                       LumeFrameToken* out_slot_token);

/*
 * Releases a previously acquired slot without submitting a frame (e.g. decode
 * error after acquire). Safe to call even after pause/drain/resume.
 */
LumePoolStatus lume_frame_pool_cancel_acquire(LumeFramePool* pool,
                                              LumeFrameToken slot_token);

/*
 * Non-blocking frame submission into a slot reserved via lume_frame_pool_acquire().
 *
 * Ownership contract:
 * - On LUME_POOL_OK: the pool takes ownership of *desc and guarantees
 *   desc->release_cb(desc->release_ctx, desc->frame_seq) will be called
 *   exactly once (on supersede, renderer release, pause/drain, or destroy),
 *   always outside the pool mutex. Any older PENDING frame is superseded
 *   immediately before this call returns.
 * - On any error: the pool does NOT take ownership and does NOT invoke
 *   desc->release_cb. If the failure is LUME_POOL_ERR_PAUSED or
 *   LUME_POOL_ERR_STALE_EPOCH, slot_token is automatically freed.
 */
LumePoolStatus lume_frame_pool_submit(LumeFramePool* pool,
                                      LumeFrameToken slot_token,
                                      const LumeFrameDescriptor* desc);

/*
 * Convenience atomic 1-step non-blocking acquire + submit for producers that
 * already hold a decoded descriptor. Follows the same ownership, supersede,
 * pause, and capacity-bound guarantees as acquire + submit.
 */
LumePoolStatus lume_frame_pool_submit_direct(LumeFramePool* pool,
                                             const LumeFrameDescriptor* desc);

/*
 * Non-blocking consumer checkout of the latest PENDING frame.
 * - Returns LUME_POOL_EMPTY if no pending frame is available.
 * - On LUME_POOL_OK, writes the descriptor to *out_desc and a unique checkout
 *   token to *out_token. The renderer MUST call lume_frame_pool_release() with
 *   *out_token once GPU scanout completes and MUST NOT invoke out_desc->release_cb
 *   directly.
 */
LumePoolStatus lume_frame_pool_consume_latest(LumeFramePool* pool,
                                              LumeFrameDescriptor* out_desc,
                                              LumeFrameToken* out_token);

/*
 * Releases a previously consumed frame after GPU scanout finishes, invoking
 * its release_cb outside the pool lock. Double-release or invalid tokens return
 * LUME_POOL_ERR_INVALID_TOKEN without invoking release_cb again.
 */
LumePoolStatus lume_frame_pool_release(LumeFramePool* pool,
                                       LumeFrameToken consume_token);

/*
 * Enters hidden/paused state:
 * - Rejects subsequent acquire/submit calls with LUME_POOL_ERR_PAUSED.
 * - Increments pool epoch so in-flight pre-pause acquired slots are rejected.
 * - Immediately drains any unconsumed PENDING frame (invoking release_cb outside
 *   the lock). Currently CONSUMED frames remain valid until the renderer calls
 *   lume_frame_pool_release() after GPU fence completion.
 * - If out_still_consumed != NULL, writes the count of frames still held by
 *   the renderer.
 */
LumePoolStatus lume_frame_pool_pause(LumeFramePool* pool,
                                     uint32_t* out_still_consumed);

/*
 * Exits hidden/paused state and increments pool epoch so any lingering
 * pre-pause acquired slots cannot inject stale frames after resume.
 */
LumePoolStatus lume_frame_pool_resume(LumeFramePool* pool);

/*
 * Flushes any unconsumed PENDING frame (invoking release_cb outside the lock)
 * and increments pool epoch without changing the paused state (e.g., on
 * resolution change or IDR reset while visible).
 */
LumePoolStatus lume_frame_pool_drain(LumeFramePool* pool,
                                     uint32_t* out_still_consumed);

/* Lock-free atomic check of whether the pool is currently paused (hidden). */
bool lume_frame_pool_is_paused(const LumeFramePool* pool);

/* Captures a thread-safe snapshot of pool occupancy and callback accounting. */
LumePoolStatus lume_frame_pool_get_stats(LumeFramePool* pool,
                                         LumeFramePoolStats* out_stats);

#ifdef __cplusplus
}
#endif

#endif /* LUME_FRAME_INGRESS_H */
