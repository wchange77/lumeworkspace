/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_VIDEO_TRANSPORT_H
#define LUME_VIDEO_TRANSPORT_H

#include <stddef.h>
#include <stdint.h>

#include "lume_tile_qos.h"

#ifdef __cplusplus
extern "C" {
#endif

/* One complete Annex-B AU, valid for the duration of the call. The transport
 * serializes delivery per tile. Use increasing seqs (maximum 2^53 - 1), with
 * a gap for lost AUs or a stream reset, and receiver CLOCK_MONOTONIC time.
 * The sink returns 0, a positive QoS refusal or a negative errno. */
typedef int (*LumeVideoAuSinkFn)(void* ctx, uint64_t seq, uint64_t capture_ts_us, const uint8_t* au, size_t len);

/* Optional PTS-preserving sink carrying decoupled capture_ts_us and true media_pts_us. */
typedef int (*LumeVideoAuPtsSinkFn)(void* ctx, uint64_t seq, uint64_t capture_ts_us,
                                    uint64_t media_pts_us, const uint8_t* au, size_t len);

/* The tile copies this table and borrows ctx until destroy succeeds.
 * start/visibility/stop run on the tile control thread. stop is idempotent
 * and joins all sink calls, including on rollback after a failed start.
 * Hidden pauses media delivery while keeping the session available.
 * request_idr can run before start or concurrently with the other calls.
 * It queues a PLI or FIR without blocking. Callbacks may not reenter tile
 * control or wait for an AU sink call from request_idr. */
typedef struct LumeVideoTransport {
    void* ctx;
    int (*start)(void* ctx, LumeVideoAuSinkFn sink, void* sink_ctx);
    void (*set_visibility)(void* ctx, LumeTileVisibility visibility);
    void (*request_idr)(void* ctx, uint32_t tile_id, uint32_t reason, uint32_t attempt);
    void (*stop)(void* ctx);
    /* Optional PTS-preserving start (NULL falls back to start()). */
    int (*start_pts)(void* ctx, LumeVideoAuPtsSinkFn sink, void* sink_ctx);
} LumeVideoTransport;

#ifdef __cplusplus
}
#endif
#endif
